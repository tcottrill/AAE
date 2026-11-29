#pragma once

#ifndef SEGAG80_SND_H
#define SEGAG80_SND_H

#include "deftypes.h"

#define SEGA_SHIFT 10	/* do not use a higher value. Values will overflow */
#define NUM_SPACFURY_SPEECH 21 //31
#define NUM_ZEKTOR_SPEECH 19
#define NUM_STARTREK_SPEECH 23
extern int NUM_SPEECH_SAMPLES;


int sega_sh_start(void);
void sega_sh_stop();
void sega_sh_speech_w(UINT16 port, UINT8 data, struct z80PortWrite* pPW);

// The emulated G80 sound boards (see segaspeech.h, segausb.h): the speech board
// (Space Fury, Zektor, Star Trek) and the Universal Sound Board (Star Trek, Tac/Scan)
// usb_volume: the USB against its own level (1.0 = as the board renders; 0.5 = 6 dB quieter), per game
void sega_boards_start(bool speech, bool usb, double usb_engine_gain, double usb_volume = 1.0);
void sega_speech_data_w(UINT16 port, UINT8 data, struct z80PortWrite* pPW);     // OUT 38h
void sega_speech_control_w(UINT16 port, UINT8 data, struct z80PortWrite* pPW);  // OUT 3Bh
void sega_usb_data_w(UINT16 port, UINT8 data, struct z80PortWrite* pPW);        // OUT 3Fh
UINT16 sega_usb_status_r(UINT16 port, struct z80PortRead* pPR);                 // IN 3Fh
void sega_usb_ram_w(unsigned offset, UINT8 data);                               // D000-DFFF write
UINT8 sega_usb_ram_r(unsigned offset);                                          // D000-DFFF read

void sega_sh_update(void);
void elim1_sh_w(UINT16 port, UINT8 data, struct z80PortWrite* pPW);
void elim2_sh_w(UINT16 port, UINT8 data, struct z80PortWrite* pPW);
void spacfury1_sh_w(UINT16 port, UINT8 data, struct z80PortWrite* pPW);
void spacfury2_sh_w(UINT16 port, UINT8 data, struct z80PortWrite* pPW);
void Zektor1_sh_w(UINT16 port, UINT8 data, struct z80PortWrite* pPW);
void Zektor2_sh_w(UINT16 port, UINT8 data, struct z80PortWrite* pPW);
void Zektor_AY8910_w(UINT16 port, UINT8 data, struct z80PortWrite* pPW);

#endif
