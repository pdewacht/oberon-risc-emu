#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "risc.h"
#include "risc-fp.h"


// Our memory layout is slightly different from the FPGA implementation:
// The FPGA uses a 20-bit address bus and thus ignores the top 12 bits,
// while we use all 32 bits. This allows us to have more than 1 megabyte
// of RAM.
//
// In the default configuration, the emulator is compatible with the
// FPGA system. But If the user requests more memory, we move the
// framebuffer to make room for a larger Oberon heap. This requires a
// custom Display.Mod.


#define DefaultMemSize      0x00100000
#define DefaultDisplayStart 0x000E7F00

#define ROMStart     0xFFFFF800
#define ROMWords     512
#define IOStart      0xFFFFFFC0


struct RISC {
  uint32_t PC;
  uint32_t R[16];
  uint32_t H;
  bool     Z, N, C, V;

  uint32_t mem_size;
  uint32_t display_start;

  uint32_t progress;
  uint32_t current_tick;
  uint32_t mouse;
  uint8_t  key_buf[16];
  uint32_t key_cnt;
  uint32_t switches;

  const struct RISC_LED *leds;
  const struct RISC_Serial *serial;
  uint32_t spi_selected;
  const struct RISC_SPI *spi[4];
  const struct RISC_Clipboard *clipboard;

  int fb_width;   // words
  int fb_height;  // lines
  struct Damage damage;

  uint32_t *RAM;
  uint32_t ROM[ROMWords];

  struct RISC_Profile profile;
};

enum {
  MOV, LSL, ASR, ROR,
  AND, ANN, IOR, XOR,
  ADD, SUB, MUL, DIV,
  FAD, FSB, FML, FDV,
};

static void risc_single_step(struct RISC *risc);
static void risc_set_register(struct RISC *risc, int reg, uint32_t value);
static uint32_t risc_load_word(struct RISC *risc, uint32_t address);
static uint8_t risc_load_byte(struct RISC *risc, uint32_t address);
static void risc_store_word(struct RISC *risc, uint32_t address, uint32_t value);
static void risc_store_byte(struct RISC *risc, uint32_t address, uint8_t value);
static uint32_t risc_load_io(struct RISC *risc, uint32_t address);
static void risc_store_io(struct RISC *risc, uint32_t address, uint32_t value);

static const uint32_t bootloader[ROMWords] = {
#include "risc-boot.inc"
};


struct RISC *risc_new() {
  struct RISC *risc = calloc(1, sizeof(*risc));
  risc->mem_size = DefaultMemSize;
  risc->display_start = DefaultDisplayStart;
  risc->fb_width = RISC_FRAMEBUFFER_WIDTH / 32;
  risc->fb_height = RISC_FRAMEBUFFER_HEIGHT;
  risc->damage = (struct Damage){
    .x1 = 0,
    .y1 = 0,
    .x2 = risc->fb_width - 1,
    .y2 = risc->fb_height - 1
  };
  risc->RAM = calloc(1, risc->mem_size);
  memcpy(risc->ROM, bootloader, sizeof(risc->ROM));
  risc_reset(risc);
  return risc;
}

void risc_configure_memory(struct RISC *risc, int megabytes_ram, int screen_width, int screen_height) {
  if (megabytes_ram < 1) {
    megabytes_ram = 1;
  }
  if (megabytes_ram > 32) {
    megabytes_ram = 32;
  }

  risc->display_start = megabytes_ram << 20;
  risc->mem_size = risc->display_start + (screen_width * screen_height) / 8;
  risc->fb_width = screen_width / 32;
  risc->fb_height = screen_height;
  risc->damage = (struct Damage){
    .x1 = 0,
    .y1 = 0,
    .x2 = risc->fb_width - 1,
    .y2 = risc->fb_height - 1
  };

  free(risc->RAM);
  risc->RAM = calloc(1, risc->mem_size);

  // Patch the new constants in the bootloader.
  uint32_t mem_lim = risc->display_start - 16;
  risc->ROM[372] = 0x61000000 + (mem_lim >> 16);
  risc->ROM[373] = 0x41160000 + (mem_lim & 0x0000FFFF);
  uint32_t stack_org = risc->display_start / 2;
  risc->ROM[376] = 0x61000000 + (stack_org >> 16);

  // Inform the display driver of the framebuffer layout.
  // This isn't a very pretty mechanism, but this way our disk images
  // should still boot on the standard FPGA system.
  risc->RAM[DefaultDisplayStart/4] = 0x53697A67;
  risc->RAM[DefaultDisplayStart/4+1] = screen_width;
  risc->RAM[DefaultDisplayStart/4+2] = screen_height;
  risc->RAM[DefaultDisplayStart/4+3] = risc->display_start;

  risc_reset(risc);
}

void risc_set_leds(struct RISC *risc, const struct RISC_LED *leds) {
  risc->leds = leds;
}

void risc_set_serial(struct RISC *risc, const struct RISC_Serial *serial) {
  risc->serial = serial;
}

void risc_set_spi(struct RISC *risc, int index, const struct RISC_SPI *spi) {
  if (index == 1 || index == 2) {
    risc->spi[index] = spi;
  }
}

void risc_set_clipboard(struct RISC *risc, const struct RISC_Clipboard *clipboard) {
  risc->clipboard = clipboard;
}

void risc_set_switches(struct RISC *risc, int switches) {
  risc->switches = switches;
}

void risc_reset(struct RISC *risc) {
  risc->PC = ROMStart/4;
}

void risc_run(struct RISC *risc, int cycles) {
  risc->progress = 20;
  // The progress value is used to detect that the RISC cpu is busy
  // waiting on the millisecond counter or on the keyboard ready
  // bit. In that case it's better to just pause emulation until the
  // next frame.
  for (int i = 0; i < cycles && risc->progress; i++) {
    risc_single_step(risc);
  }
}

static void risc_single_step(struct RISC *risc) {
  uint32_t ir;
  if (risc->PC < risc->mem_size / 4) {
    ir = risc->RAM[risc->PC];
  } else if (risc->PC >= ROMStart/4 && risc->PC < ROMStart/4 + ROMWords) {
    ir = risc->ROM[risc->PC - ROMStart/4];
  } else {
    fprintf(stderr, "Branched into the void (PC=0x%08X), resetting...\n", risc->PC);
    risc_reset(risc);
    return;
  }
  risc->PC++;

  const uint32_t pbit = 0x80000000;
  const uint32_t qbit = 0x40000000;
  const uint32_t ubit = 0x20000000;
  const uint32_t vbit = 0x10000000;

  if ((ir & pbit) == 0) {
    // Register instructions
    uint32_t a  = (ir & 0x0F000000) >> 24;
    uint32_t b  = (ir & 0x00F00000) >> 20;
    uint32_t op = (ir & 0x000F0000) >> 16;
    uint32_t im =  ir & 0x0000FFFF;
    uint32_t c  =  ir & 0x0000000F;

    uint32_t a_val, b_val, c_val;
    b_val = risc->R[b];
    if ((ir & qbit) == 0) {
      c_val = risc->R[c];
    } else if ((ir & vbit) == 0) {
      c_val = im;
    } else {
      c_val = 0xFFFF0000 | im;
    }

    switch (op) {
      case MOV: {
        risc->profile.alu_ops++;
        risc->profile.cyc_alu += 1;
        risc->profile.cyc_total += 1;
        if ((ir & ubit) == 0) {
          a_val = c_val;
        } else if ((ir & qbit) != 0) {
          a_val = c_val << 16;
        } else if ((ir & vbit) != 0) {
          a_val = 0xD0 |   // ???
            (risc->N * 0x80000000U) |
            (risc->Z * 0x40000000U) |
            (risc->C * 0x20000000U) |
            (risc->V * 0x10000000U);
        } else {
          a_val = risc->H;
        }
        break;
      }
      case LSL: {
        risc->profile.alu_ops++;
        risc->profile.cyc_alu += 1;
        risc->profile.cyc_total += 1;
        a_val = b_val << (c_val & 31);
        break;
      }
      case ASR: {
        risc->profile.alu_ops++;
        risc->profile.cyc_alu += 1;
        risc->profile.cyc_total += 1;
        a_val = ((int32_t)b_val) >> (c_val & 31);
        break;
      }
      case ROR: {
        risc->profile.alu_ops++;
        risc->profile.cyc_alu += 1;
        risc->profile.cyc_total += 1;
        a_val = (b_val >> (c_val & 31)) | (b_val << (-c_val & 31));
        break;
      }
      case AND: {
        risc->profile.alu_ops++;
        risc->profile.cyc_alu += 1;
        risc->profile.cyc_total += 1;
        a_val = b_val & c_val;
        break;
      }
      case ANN: {
        risc->profile.alu_ops++;
        risc->profile.cyc_alu += 1;
        risc->profile.cyc_total += 1;
        a_val = b_val & ~c_val;
        break;
      }
      case IOR: {
        risc->profile.alu_ops++;
        risc->profile.cyc_alu += 1;
        risc->profile.cyc_total += 1;
        a_val = b_val | c_val;
        break;
      }
      case XOR: {
        risc->profile.alu_ops++;
        risc->profile.cyc_alu += 1;
        risc->profile.cyc_total += 1;
        a_val = b_val ^ c_val;
        break;
      }
      case ADD: {
        risc->profile.alu_ops++;
        risc->profile.cyc_alu += 1;
        risc->profile.cyc_total += 1;
        a_val = b_val + c_val;
        if ((ir & ubit) != 0) {
          a_val += risc->C;
        }
        risc->C = a_val < b_val;
        risc->V = ((a_val ^ c_val) & (a_val ^ b_val)) >> 31;
        break;
      }
      case SUB: {
        risc->profile.alu_ops++;
        risc->profile.cyc_alu += 1;
        risc->profile.cyc_total += 1;
        a_val = b_val - c_val;
        if ((ir & ubit) != 0) {
          a_val -= risc->C;
        }
        risc->C = a_val > b_val;
        risc->V = ((b_val ^ c_val) & (a_val ^ b_val)) >> 31;
        break;
      }
      case MUL: {
        risc->profile.mul_ops++;
        risc->profile.cyc_mul += 4;
        risc->profile.cyc_total += 4;
        uint64_t tmp;
        if ((ir & ubit) == 0) {
          tmp = (int64_t)(int32_t)b_val * (int64_t)(int32_t)c_val;
        } else {
          tmp = (uint64_t)b_val * (uint64_t)c_val;
        }
        a_val = (uint32_t)tmp;
        risc->H = (uint32_t)(tmp >> 32);
        break;
      }
      case DIV: {
        risc->profile.other_ops++;
        risc->profile.cyc_other += 4;
        risc->profile.cyc_total += 4;
        if ((int32_t)c_val > 0) {
          if ((ir & ubit) == 0) {
            a_val = (int32_t)b_val / (int32_t)c_val;
            risc->H = (int32_t)b_val % (int32_t)c_val;
            if ((int32_t)risc->H < 0) {
              a_val--;
              risc->H += c_val;
            }
          } else {
            a_val = b_val / c_val;
            risc->H = b_val % c_val;
          }
        } else {
          struct idiv q = idiv(b_val, c_val, ir & ubit);
          a_val = q.quot;
          risc->H = q.rem;
        }
        break;
      }
      case FAD: {
        risc->profile.other_ops++;
        risc->profile.cyc_other += 4;
        risc->profile.cyc_total += 4;
        a_val = fp_add(b_val, c_val, ir & ubit, ir & vbit);
        break;
      }
      case FSB: {
        risc->profile.other_ops++;
        risc->profile.cyc_other += 4;
        risc->profile.cyc_total += 4;
        a_val = fp_add(b_val, c_val ^ 0x80000000, ir & ubit, ir & vbit);
        break;
      }
      case FML: {
        risc->profile.other_ops++;
        risc->profile.cyc_other += 4;
        risc->profile.cyc_total += 4;
        a_val = fp_mul(b_val, c_val);
        break;
      }
      case FDV: {
        risc->profile.other_ops++;
        risc->profile.cyc_other += 4;
        risc->profile.cyc_total += 4;
        a_val = fp_div(b_val, c_val);
        break;
      }
      default: {
        abort();  // unreachable
      }
    }
    risc->profile.inst_count++;
    risc_set_register(risc, a, a_val);
  }
  else if ((ir & qbit) == 0) {
    // Memory instructions
    risc->profile.ldst_ops++;
    risc->profile.cyc_ldst += 2;
    risc->profile.cyc_total += 2;
    risc->profile.inst_count++;
    uint32_t a = (ir & 0x0F000000) >> 24;
    uint32_t b = (ir & 0x00F00000) >> 20;
    int32_t off = ir & 0x000FFFFF;
    off = (off ^ 0x00080000) - 0x00080000;  // sign-extend

    uint32_t address = risc->R[b] + off;
    if ((ir & ubit) == 0) {
      uint32_t a_val;
      if ((ir & vbit) == 0) {
        a_val = risc_load_word(risc, address);
      } else {
        a_val = risc_load_byte(risc, address);
      }
      risc_set_register(risc, a, a_val);
    } else {
      if ((ir & vbit) == 0) {
        risc_store_word(risc, address, risc->R[a]);
      } else {
        risc_store_byte(risc, address, (uint8_t)risc->R[a]);
      }
    }
  }
  else {
    // Branch instructions
    risc->profile.branch_ops++;
    risc->profile.inst_count++;
    bool t = (ir >> 27) & 1;
    switch ((ir >> 24) & 7) {
      case 0: t ^= risc->N; break;
      case 1: t ^= risc->Z; break;
      case 2: t ^= risc->C; break;
      case 3: t ^= risc->V; break;
      case 4: t ^= risc->C | risc->Z; break;
      case 5: t ^= risc->N ^ risc->V; break;
      case 6: t ^= (risc->N ^ risc->V) | risc->Z; break;
      case 7: t ^= true; break;
      default: abort();  // unreachable
    }
    if (t) {
      risc->profile.branch_taken++;
      risc->profile.cyc_branch += 2;
      risc->profile.cyc_total += 2;
      if ((ir & vbit) != 0) {
        risc_set_register(risc, 15, risc->PC * 4);
      }
      if ((ir & ubit) == 0) {
        uint32_t c = ir & 0x0000000F;
        risc->PC = risc->R[c] / 4;
      } else {
        int32_t off = ir & 0x00FFFFFF;
        off = (off ^ 0x00800000) - 0x00800000;  // sign-extend
        risc->PC = risc->PC + off;
      }
    } else {
      risc->profile.branch_not_taken++;
      risc->profile.cyc_branch += 1;
      risc->profile.cyc_total += 1;
    }
  }
}

static void risc_set_register(struct RISC *risc, int reg, uint32_t value) {
  risc->R[reg] = value;
  risc->Z = value == 0;
  risc->N = (int32_t)value < 0;
}

static uint32_t risc_load_word(struct RISC *risc, uint32_t address) {
  if (address < risc->mem_size) {
    return risc->RAM[address/4];
  } else {
    return risc_load_io(risc, address);
  }
}

static uint8_t risc_load_byte(struct RISC *risc, uint32_t address) {
  uint32_t w = risc_load_word(risc, address);
  return (uint8_t)(w >> (address % 4 * 8));
}

static void risc_update_damage(struct RISC *risc, int w) {
  int row = w / risc->fb_width;
  int col = w % risc->fb_width;
  if (row < risc->fb_height) {
    if (col < risc->damage.x1) {
      risc->damage.x1 = col;
    }
    if (col > risc->damage.x2) {
      risc->damage.x2 = col;
    }
    if (row < risc->damage.y1) {
      risc->damage.y1 = row;
    }
    if (row > risc->damage.y2) {
      risc->damage.y2 = row;
    }
  }
}

static void risc_store_word(struct RISC *risc, uint32_t address, uint32_t value) {
  if (address < risc->display_start) {
    risc->RAM[address/4] = value;
  } else if (address < risc->mem_size) {
    risc->RAM[address/4] = value;
    risc_update_damage(risc, address/4 - risc->display_start/4);
  } else {
    risc_store_io(risc, address, value);
  }
}

static void risc_store_byte(struct RISC *risc, uint32_t address, uint8_t value) {
  if (address < risc->mem_size) {
    uint32_t w = risc_load_word(risc, address);
    uint32_t shift = (address & 3) * 8;
    w &= ~(0xFFu << shift);
    w |= (uint32_t)value << shift;
    risc_store_word(risc, address, w);
  } else {
    risc_store_io(risc, address, (uint32_t)value);
  }
}

static uint32_t risc_load_io(struct RISC *risc, uint32_t address) {
  switch (address - IOStart) {
    case 0: {
      // Millisecond counter
      risc->progress--;
      return risc->current_tick;
    }
    case 4: {
      // Switches
      return risc->switches;
    }
    case 8: {
      // RS232 data
      if (risc->serial) {
        return risc->serial->read_data(risc->serial);
      }
      return 0;
    }
    case 12: {
      // RS232 status
      if (risc->serial) {
        return risc->serial->read_status(risc->serial);
      }
      return 0;
    }
    case 16: {
      // SPI data
      const struct RISC_SPI *spi = risc->spi[risc->spi_selected];
      if (spi != NULL) {
        return spi->read_data(spi);
      }
      return 255;
    }
    case 20: {
      // SPI status
      // Bit 0: rx ready
      // Other bits unused
      return 1;
    }
    case 24: {
      // Mouse input / keyboard status
      uint32_t mouse = risc->mouse;
      if (risc->key_cnt > 0) {
        mouse |= 0x10000000;
      } else {
        risc->progress--;
      }
      return mouse;
    }
    case 28: {
      // Keyboard input
      if (risc->key_cnt > 0) {
        uint8_t scancode = risc->key_buf[0];
        risc->key_cnt--;
        memmove(&risc->key_buf[0], &risc->key_buf[1], risc->key_cnt);
        return scancode;
      }
      return 0;
    }
    case 40: {
      // Clipboard control
      if (risc->clipboard) {
        return risc->clipboard->read_control(risc->clipboard);
      }
      return 0;
    }
    case 44: {
      // Clipboard data
      if (risc->clipboard) {
        return risc->clipboard->read_data(risc->clipboard);
      }
      return 0;
    }
    default: {
      return 0;
    }
  }
}

static void risc_store_io(struct RISC *risc, uint32_t address, uint32_t value) {
  switch (address - IOStart) {
    case 4: {
      // LED control
      if (risc->leds) {
        risc->leds->write(risc->leds, value);
      }
      break;
    }
    case 8: {
      // RS232 data
      if (risc->serial) {
        risc->serial->write_data(risc->serial, value);
      }
      break;
    }
    case 16: {
      // SPI write
      const struct RISC_SPI *spi = risc->spi[risc->spi_selected];
      if (spi != NULL) {
        spi->write_data(spi, value);
      }
      break;
    }
    case 20: {
      // SPI control
      // Bit 0-1: slave select
      // Bit 2:   fast mode
      // Bit 3:   netwerk enable
      // Other bits unused
      risc->spi_selected = value & 3;
      break;
    }
    case 40: {
      // Clipboard control
      if (risc->clipboard) {
        risc->clipboard->write_control(risc->clipboard, value);
      }
      break;
    }
    case 44: {
      // Clipboard data
      if (risc->clipboard) {
        risc->clipboard->write_data(risc->clipboard, value);
      }
      break;
    }
  }
}


void risc_set_time(struct RISC *risc, uint32_t tick) {
  risc->current_tick = tick;
}

void risc_mouse_moved(struct RISC *risc, int mouse_x, int mouse_y) {
  if (mouse_x >= 0 && mouse_x < 4096) {
    risc->mouse = (risc->mouse & ~0x00000FFF) | mouse_x;
  }
  if (mouse_y >= 0 && mouse_y < 4096) {
    risc->mouse = (risc->mouse & ~0x00FFF000) | (mouse_y << 12);
  }
}

void risc_mouse_button(struct RISC *risc, int button, bool down) {
  if (button >= 1 && button < 4) {
    uint32_t bit = 1 << (27 - button);
    if (down) {
      risc->mouse |= bit;
    } else {
      risc->mouse &= ~bit;
    }
  }
}

void risc_keyboard_input(struct RISC *risc, uint8_t *scancodes, uint32_t len) {
  if (sizeof(risc->key_buf) - risc->key_cnt >= len) {
    memmove(&risc->key_buf[risc->key_cnt], scancodes, len);
    risc->key_cnt += len;
  }
}

uint32_t *risc_get_framebuffer_ptr(struct RISC *risc) {
  return &risc->RAM[risc->display_start/4];
}

struct Damage risc_get_framebuffer_damage(struct RISC *risc) {
  struct Damage dmg = risc->damage;
  risc->damage = (struct Damage){
    .x1 = risc->fb_width,
    .x2 = 0,
    .y1 = risc->fb_height,
    .y2 = 0
  };
  return dmg;
}

void risc_profile_reset(struct RISC *risc) {
  memset(&risc->profile, 0, sizeof(risc->profile));
}

struct RISC_Profile risc_profile_get(const struct RISC *risc) {
  return risc->profile;
}

int risc_profile_dump_json(const struct RISC *risc, const char *path) {
  FILE *fp = fopen(path, "w");
  if (!fp) {
    return -1;
  }
  const struct RISC_Profile *p = &risc->profile;
  fprintf(fp,
    "{\n"
    "  \"cyc_total\": %llu,\n"
    "  \"cyc_alu\": %llu,\n"
    "  \"cyc_mul\": %llu,\n"
    "  \"cyc_ldst\": %llu,\n"
    "  \"cyc_branch\": %llu,\n"
    "  \"cyc_other\": %llu,\n"
    "  \"inst_count\": %llu,\n"
    "  \"alu_ops\": %llu,\n"
    "  \"mul_ops\": %llu,\n"
    "  \"ldst_ops\": %llu,\n"
    "  \"branch_ops\": %llu,\n"
    "  \"branch_taken\": %llu,\n"
    "  \"branch_not_taken\": %llu,\n"
    "  \"other_ops\": %llu\n"
    "}\n",
    (unsigned long long)p->cyc_total,
    (unsigned long long)p->cyc_alu,
    (unsigned long long)p->cyc_mul,
    (unsigned long long)p->cyc_ldst,
    (unsigned long long)p->cyc_branch,
    (unsigned long long)p->cyc_other,
    (unsigned long long)p->inst_count,
    (unsigned long long)p->alu_ops,
    (unsigned long long)p->mul_ops,
    (unsigned long long)p->ldst_ops,
    (unsigned long long)p->branch_ops,
    (unsigned long long)p->branch_taken,
    (unsigned long long)p->branch_not_taken,
    (unsigned long long)p->other_ops);
  fclose(fp);
  return 0;
}

void risc_set_pc(struct RISC *risc, uint32_t word_pc) {
  risc->PC = word_pc;
}

uint32_t risc_get_pc(const struct RISC *risc) {
  return risc->PC;
}

void risc_set_reg(struct RISC *risc, int reg, uint32_t value) {
  if (reg >= 0 && reg < 16) {
    risc->R[reg] = value;
  }
}

uint32_t risc_get_reg(const struct RISC *risc, int reg) {
  if (reg >= 0 && reg < 16) {
    return risc->R[reg];
  }
  return 0;
}

void risc_write_ram_word(struct RISC *risc, uint32_t byte_addr, uint32_t value) {
  if (byte_addr < risc->mem_size) {
    risc->RAM[byte_addr / 4] = value;
  }
}

uint32_t risc_read_ram_word(const struct RISC *risc, uint32_t byte_addr) {
  if (byte_addr < risc->mem_size) {
    return risc->RAM[byte_addr / 4];
  }
  return 0;
}

int risc_run_until_pc(struct RISC *risc, uint32_t halt_word_pc, uint32_t max_steps) {
  for (uint32_t i = 0; i < max_steps; i++) {
    if (risc->PC == halt_word_pc) {
      return 0;
    }
    risc_single_step(risc);
  }
  return -1;
}
