#ifndef RISC_H
#define RISC_H

#include <stdbool.h>
#include <stdint.h>
#include "risc-io.h"

// This is the standard size of the framebuffer, can be overridden.
#define RISC_FRAMEBUFFER_WIDTH 1024
#define RISC_FRAMEBUFFER_HEIGHT 768

struct RISC;

struct Damage {
  int x1, x2, y1, y2;
};

struct RISC *risc_new(void);
void risc_configure_memory(struct RISC *risc, int megabytes_ram, int screen_width, int screen_height);
void risc_set_leds(struct RISC *risc, const struct RISC_LED *leds);
void risc_set_serial(struct RISC *risc, const struct RISC_Serial *serial);
void risc_set_spi(struct RISC *risc, int index, const struct RISC_SPI *spi);
void risc_set_clipboard(struct RISC *risc, const struct RISC_Clipboard *clipboard);
void risc_set_switches(struct RISC *risc, int switches);

void risc_reset(struct RISC *risc);
void risc_run(struct RISC *risc, int cycles);
void risc_set_time(struct RISC *risc, uint32_t tick);
void risc_mouse_moved(struct RISC *risc, int mouse_x, int mouse_y);
void risc_mouse_button(struct RISC *risc, int button, bool down);
void risc_keyboard_input(struct RISC *risc, uint8_t *scancodes, uint32_t len);

uint32_t *risc_get_framebuffer_ptr(struct RISC *risc);
struct Damage risc_get_framebuffer_damage(struct RISC *risc);

// --- Profiling & headless cycle-model instrumentation (SPEC.md) ---
struct RISC_Profile {
  uint64_t cyc_total;
  uint64_t cyc_alu;
  uint64_t cyc_mul;
  uint64_t cyc_ldst;
  uint64_t cyc_branch;
  uint64_t cyc_other;
  uint64_t inst_count;
  uint64_t alu_ops;
  uint64_t mul_ops;
  uint64_t ldst_ops;
  uint64_t branch_ops;
  uint64_t branch_taken;
  uint64_t branch_not_taken;
  uint64_t other_ops;
};

void risc_profile_reset(struct RISC *risc);
struct RISC_Profile risc_profile_get(const struct RISC *risc);
int risc_profile_dump_json(const struct RISC *risc, const char *path);

void risc_set_pc(struct RISC *risc, uint32_t word_pc);
uint32_t risc_get_pc(const struct RISC *risc);
void risc_set_reg(struct RISC *risc, int reg, uint32_t value);
uint32_t risc_get_reg(const struct RISC *risc, int reg);
void risc_write_ram_word(struct RISC *risc, uint32_t byte_addr, uint32_t value);
uint32_t risc_read_ram_word(const struct RISC *risc, uint32_t byte_addr);
int risc_run_until_pc(struct RISC *risc, uint32_t halt_word_pc, uint32_t max_steps);

#endif  // RISC_H
