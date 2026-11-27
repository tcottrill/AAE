// -----------------------------------------------------------------------------
// YM2151 (OPM) sound chip for AAE: host glue (AAE-original file).
//
// Wraps the synthesis core in ym2151_core.{h,cpp} (a port of the MAME 0.77
// YM2151 emulator by Jarek Burczynski) with AAE's mixer stream, mid-frame
// catch-up and AAE timers. See docs/superpowers/specs/2026-11-25-ym2151-design.md.
//
// Licence: GPL v2 or later, like the rest of AAE.
// -----------------------------------------------------------------------------
#ifndef YM2151_H
#define YM2151_H

#include <cstdint>
#include "aae_mame_driver.h"

constexpr int MAX_2151 = 2;

struct YM2151Config {
    int num_chips;                              // 1..MAX_2151
    int clock;                                  // Hz, e.g. 3579580
    int cpu;                                    // CPU that writes the chip; timers count its clock
    int mixing_level[MAX_2151];                 // 0..255, fed to sample_set_volume_mixer; 0 is silent.
                                                // MAME's YM3012_VOL(50,..) per side maps to whatever
                                                // level the driver chooses; no automatic mapping.
    void (*irq_handler[MAX_2151])(int state);   // nullable
    void (*port_write[MAX_2151])(int data);     // nullable, CT1/CT2
};

// Lifecycle. ym2151_sh_update is called once per frame.
int     ym2151_sh_start(const YM2151Config* cfg);   // 0 = ok
void    ym2151_sh_stop(void);
void    ym2151_sh_update(void);
void    ym2151_reset(int chip);                     // -1 = all. Does not lower the IRQ line; the driver
                                                    // clears its CPU's FIRQ itself on reset (matches MAME 0.77)

// Direct access
uint8_t ym2151_status_r(int chip);
void    ym2151_register_w(int chip, uint8_t reg);
void    ym2151_data_w(int chip, uint8_t data);

// MEM_ADDR trampolines (the address argument is ignored)
uint8_t ym2151_status_port_0_r  (uint32_t addr,                struct MemoryReadByte*  mrb);
void    ym2151_register_port_0_w(uint32_t addr, uint8_t data,  struct MemoryWriteByte* mwb);
void    ym2151_data_port_0_w    (uint32_t addr, uint8_t data,  struct MemoryWriteByte* mwb);
uint8_t ym2151_status_port_1_r  (uint32_t addr,                struct MemoryReadByte*  mrb);
void    ym2151_register_port_1_w(uint32_t addr, uint8_t data,  struct MemoryWriteByte* mwb);
void    ym2151_data_port_1_w    (uint32_t addr, uint8_t data,  struct MemoryWriteByte* mwb);

#endif
