//==========================================================================
// AAE is a poorly written M.A.M.E (TM) derivitave based on early MAME
// code, 0.29 through .90 mixed with code of my own. This emulator was
// created solely for my amusement and learning and is provided only
// as an archival experience.
//
// All MAME code used and abused in this emulator remains the copyright
// of the dedicated people who spend countless hours creating it. All
// MAME code should be annotated as belonging to the MAME TEAM.
//
// THE CODE BELOW IS FROM MAME and COPYRIGHT the MAME TEAM.
//==========================================================================

#include "quantum.h"
#include "aae_mame_driver.h"
#include "driver_registry.h"
#include "cpu_control.h"
#include "mame_late_avgdvg.h"
#include "c012294_interface.h"
#include "timer.h"
#include "config.h"     // config.debug_profile_code
#include "machine_clock.h"


/*
QUANTUM MEMORY MAP (per schem):

000000-003FFF	ROM0
004000-004FFF	ROM1
008000-00BFFF	ROM2
00C000-00FFFF	ROM3
010000-013FFF	ROM4

018000-01BFFF	RAM0
01C000-01CFFF	RAM1

940000			TRACKBALL
948000			SWITCHES
950000			COLORRAM
958000			CONTROL (LED and coin control)
960000-970000	RECALL (nvram read)
968000			VGRST (vector reset)
970000			VGGO (vector go)
978000			WDCLR (watchdog)
900000			NVRAM (nvram write)
840000			I/OS (sound and dip switches)
800000-801FFF	VMEM (vector display list)
940000			I/O (shematic label really - covered above)
900000			DTACK1
*/

ART_START(quantumart)
ART_LOAD("custom.zip", "vert_mask.png", ART_TEX, 2)
ART_END

unsigned char program_rom[0x14000];
unsigned char main_ram[0x5000];
unsigned char nv_ram[0x200];
/* Vector RAM (0x800000-0x801fff). The 68K core stores words byteswapped in
 * base arrays (see byteswap of program_rom), so the AVG engine can read this
 * as a UINT16 array via quantum_vectorram. */
static unsigned char quantum_vram[0x2000];

// IRQ1 rate. The board's IRQ is the 3 kHz clock divided by 12:
// 12.096 MHz / 4096 / 12 = 246.09375 Hz (MAME: CLOCK_3KHZ / 12), one every
// 24,576 cycles of the 6.048 MHz 68000. The entries are declared at 60 fps
// with ipf 4 and this firing on every pass, and init_quantum calls
// mclock::declare_246hz_board() (machine_clock.h, VIDEO SETUP > DISPLAY SYNC).
// By default the whole board - CPU, POKEYs, vector generator - is underclocked
// 2.5%: a frame is 98,304 CPU cycles and the four passes are the board's own
// 24,576 cycles apart, locked to a 60 Hz display. In "board" mode the clocks
// are real and mclock replaces the passes with a 246.09375 Hz timer calling
// this same function. (It was once ipf 3 = 180 Hz, ~27% slow.)
static int quantum_irq_count = 0;   // debug: IRQs since the last per-second log

void  quantum_interrupt()
{
	cpu_do_int_imm(CPU0, INT_TYPE_68K1);
	quantum_irq_count++;
}

READ16_HANDLER(quantum_trackball_r)
{
	return (readinputportbytag("IN3") << 4) | readinputportbytag("IN2");
}

READ16_HANDLER(quantum_switches_r)
{
	return (input_port_0_r(0) | (avgdvg_done() ? 1 : 0));
}

// Quantum's two DIP banks sit on the pot pins of the two POKEYs (DSW0 on the
// first, DSW1 on the second; switch n on pot line n). The bank byte is the
// pin mask (POKEY D27): a set bit is a line that never trips, so a scan
// latches 228/229 in POTn (bit 7 set) and ALLPOT shows the bit while the scan
// runs; a clear bit is a line that never loads (POTn stays 0, bit 7 clear).
// MAME 0.286 has only per-line pot_r handlers returning $80/$00 per switch,
// the same bit 7 in POTn; the per-line handlers this driver used to carry
// next to these were redundant (the adapter's mask wins) and are gone.
static int quantum_allpot_1_r(int) { return readinputportbytag("DSW0") & 0xFF; }
static int quantum_allpot_2_r(int) { return readinputportbytag("DSW1") & 0xFF; }

WRITE16_HANDLER(quantum_led_write)
{
	if (data & 0xff)
	{
		/* bits 0 and 1 are coin counters */
		//coin_counter_w(0, data & 2);
		//coin_counter_w(1, data & 1);
		/* bit 3 = select second trackball for cocktail mode? */

		/* bits 4 and 5 are LED controls */
		set_led_status(0, data & 0x10);
		set_led_status(1, data & 0x20);
		/* bits 6 and 7 flip screen */
		//vector_set_flip_x (data & 0x40);
		//vector_set_flip_y (data & 0x80);
		//vector_set_swap_xy(1);	/* vertical game */
	}
}

READ16_HANDLER(MRA_NOP16)
{
	return 0;
}

READ16_HANDLER(quantum_snd_read)
{
	if (address & 0x20)
		return pokey2_r((address >> 1) % 0x10);
	else
		return pokey1_r((address >> 1) % 0x10);
}

WRITE16_HANDLER(quantum_snd_write)
{
	// A5 (address bit 5) selects the chip; address bits 4..1 are the register.
	// Both POKEYs take the low data byte. 
	if (address & 0x20)
		pokey2_w((address >> 1) & 0x0f, data & 0xff);
	else
		pokey1_w((address >> 1) & 0x0f, data & 0xff);
}


static struct POKEYinterface pokey_interface =
{
	2,	/* 2 chips */
	600000,        /* .6 MHz? (hand tuned) */
	{ 75,75 },
	/* The 8 pot handlers: none, the DIP banks are the pin masks below */
	{ 0, 0 },
	{ 0, 0 },
	{ 0, 0 },
	{ 0, 0 },
	{ 0, 0 },
	{ 0, 0 },
	{ 0, 0 },
	{ 0, 0 },
	/* The allpot handler: DSW0 / DSW1 as the pot pin masks */
	{ quantum_allpot_1_r, quantum_allpot_2_r },
};



MEM_READ(QuantumReadByte)
MEM_ADDR8(0x000000, 0x013fff, NULL, program_rom)
MEM_ADDR8(0x018000, 0x01cfff, NULL, main_ram)
/* Vector RAM must be byte-accessible too: the POST RAM test uses byte
 * writes/reads and reports "RAM 0" if they don't stick. The 68K core's
 * byte macros (B[A^1]) handle the word byte-order. */
MEM_ADDR8(0x800000, 0x801fff, NULL, quantum_vram)
MEM_END

MEM_WRITE(QuantumWriteByte)
MEM_ADDR8(0x000000, 0x013fff, MWA_ROM, NULL)
MEM_ADDR8(0x018000, 0x01cfff, NULL, main_ram)
MEM_ADDR8(0x800000, 0x801fff, NULL, quantum_vram)
MEM_END

MEM_READ16(QuantumReadWord)
MEM_ADDR16(0x000000, 0x013fff, NULL, program_rom)
MEM_ADDR16(0x018000, 0x01cfff, NULL, main_ram)
MEM_ADDR16(0x800000, 0x801fff, NULL, quantum_vram)
MEM_ADDR16(0x840000, 0x84003f, quantum_snd_read, NULL)
MEM_ADDR16(0x900000, 0x9001ff, NULL, nv_ram)
MEM_ADDR16(0x940000, 0x940001, quantum_trackball_r, NULL)
MEM_ADDR16(0x948000, 0x948001, quantum_switches_r, NULL)
MEM_ADDR16(0x950000, 0x95001f, NULL, quantum_colorram)
MEM_ADDR16(0x960000, 0x9601ff, MRA_NOP16, NULL)
/* VGGO is write-only, as in current MAME. The game starts pictures with
 * CLR.W, whose read-before-write cycle (the real 68000 does it too) lands
 * here; it must not start the vector generator. Mapped so it doesn't log
 * "unhandled r16" on every picture. */
MEM_ADDR16(0x970000, 0x970001, MRA_NOP16, NULL)
MEM_ADDR16(0x978000, 0x978001, MRA_NOP16, NULL)
MEM_END

MEM_WRITE16(QuantumWriteWord)
MEM_ADDR16(0x000000, 0x013fff, MWA_ROM16, NULL)
MEM_ADDR16(0x018000, 0x01cfff, NULL, main_ram)
MEM_ADDR16(0x800000, 0x801fff, NULL, quantum_vram)
MEM_ADDR16(0x840000, 0x84003f, quantum_snd_write, NULL)
MEM_ADDR16(0x900000, 0x9001ff, NULL, nv_ram)
MEM_ADDR16(0x950000, 0x95001f, NULL, quantum_colorram)
MEM_ADDR16(0x958000, 0x958001, quantum_led_write, NULL)
MEM_ADDR16(0x960000, 0x960001, MWA_NOP16, NULL)
MEM_ADDR16(0x968000, 0x968001, avgdvg_reset_word_w, NULL)
MEM_ADDR16(0x970000, 0x970001, avgdvg_go_word_w, NULL)   /* VGGO (MAME 0.111) */
MEM_ADDR16(0x978000, 0x978001, watchdog_reset_w16, NULL) /* watchdog, NOT VGGO */
MEM_END

void run_quantum()
{
	watchdog_reset_w(0, 0, 0);
	pokey_sh_update();
	/* debug: delivered IRQ rate, expect 240 per 60 frames */
	if (config.debug_profile_code)
	{
		static int frames = 0;
		if (++frames >= Machine->gamedrv->fps)
		{
			LOG_INFO("quantum: IRQs in the last %d frames = %d (expect 240)",
				frames, quantum_irq_count);
			frames = 0; quantum_irq_count = 0;
		}
	}
}

int init_quantum()
{
	mclock::declare_246hz_board();   // DISPLAY SYNC; must precede the POKEYs and every timer
	LOG_INFO("Starting Quantum Init");
	memset(main_ram, 0x00, sizeof(main_ram));
	memset(quantum_vram, 0x00, sizeof(quantum_vram));
	memset(nv_ram, 0x00, sizeof(nv_ram));
	nvram_set_region(nv_ram, 0x200, 0xff);
	// program_rom is fully overwritten by the memcpy below; no memset needed.

	memcpy(program_rom, Machine->memory_region[CPU0], 0x14000);
	byteswap(program_rom, 0x14000);

	quantum_vectorram = (UINT16 *)quantum_vram;
	avg_start_quantum();

	pokey_sh_start(&pokey_interface);
	LOG_INFO("End Quantum Init");
	return 0;
}

void end_quantum()
{
	pokey_sh_stop();
}

INPUT_PORTS_START(quantum)
PORT_START("IN0")	/* IN0 */
/* YHALT here MUST BE ALWAYS 0  */
PORT_BIT(0x01, IP_ACTIVE_HIGH, IPT_UNKNOWN)	/* vg YHALT */
PORT_BIT(0x02, IP_ACTIVE_LOW, IPT_COIN3)
PORT_BIT(0x04, IP_ACTIVE_LOW, IPT_START1)
PORT_BIT(0x08, IP_ACTIVE_LOW, IPT_START2)
PORT_BIT(0x10, IP_ACTIVE_LOW, IPT_COIN2)
PORT_BIT(0x20, IP_ACTIVE_LOW, IPT_COIN1)
PORT_BIT(0x40, IP_ACTIVE_LOW, IPT_UNKNOWN)
PORT_BITX(0x80, 0x80, IPT_DIPSWITCH_NAME | IPF_TOGGLE, DEF_STR(Service_Mode), OSD_KEY_F2, IP_JOY_NONE)
PORT_DIPSETTING(0x80, DEF_STR(Off))
PORT_DIPSETTING(0x00, DEF_STR(On))

/* first POKEY is SW2, second is SW1 -- more confusion! */
PORT_START("DSW0") /* DSW0 */
PORT_DIPNAME(0xc0, 0x00, DEF_STR(Coinage))
PORT_DIPSETTING(0x80, DEF_STR(2C_1C))
PORT_DIPSETTING(0x00, DEF_STR(1C_1C))
PORT_DIPSETTING(0xc0, DEF_STR(1C_2C))
PORT_DIPSETTING(0x40, DEF_STR(Free_Play))
PORT_DIPNAME(0x30, 0x00, "Right Coin")
PORT_DIPSETTING(0x00, "*1")
PORT_DIPSETTING(0x20, "*4")
PORT_DIPSETTING(0x10, "*5")
PORT_DIPSETTING(0x30, "*6")
PORT_DIPNAME(0x08, 0x00, "Left Coin")
PORT_DIPSETTING(0x00, "*1")
PORT_DIPSETTING(0x08, "*2")
PORT_DIPNAME(0x07, 0x00, "Bonus Coins")
PORT_DIPSETTING(0x00, "None")
PORT_DIPSETTING(0x01, "1 each 5")
PORT_DIPSETTING(0x02, "1 each 4")
PORT_DIPSETTING(0x05, "1 each 3")
PORT_DIPSETTING(0x06, "2 each 4")
PORT_START("DSW1") /* DSW1 */
PORT_BIT(0xff, IP_ACTIVE_HIGH, IPT_UNKNOWN)
PORT_START("IN2")     // IN2
PORT_ANALOG(0x0f, 0, IPT_TRACKBALL_Y | IPF_REVERSE, 10, 10, 0, 0)
PORT_START("IN3")      // IN3
PORT_ANALOG(0x0f, 0, IPT_TRACKBALL_X, 10, 10, 0, 0)
INPUT_PORTS_END

ROM_START(quantum)
ROM_REGION(0x14000, REGION_CPU1, 0)
ROM_LOAD16_BYTE("136016-201.2e", 0x000000, 0x002000, CRC(7e7be63a) SHA1(11b2d0168cdbaa7a48656b77abc0bcbe9408fe84))
ROM_LOAD16_BYTE("136016-206.3e", 0x000001, 0x002000, CRC(2d8f5759) SHA1(54b0388ef44b5d34e621b48b465566aa16887e8f))
ROM_LOAD16_BYTE("136016-102.2f", 0x004000, 0x002000, CRC(408d34f4) SHA1(9a30debd1240b9c103134701943c94d6b48b926d))
ROM_LOAD16_BYTE("136016-107.3f", 0x004001, 0x002000, CRC(63154484) SHA1(c098cdbc339c9ea291c4c4fb203c60b3284e894a))
ROM_LOAD16_BYTE("136016-203.2hj", 0x008000, 0x002000, CRC(bdc52fad) SHA1(c8ede54a4f7f555adffa5b4bfea6bf646a0d02d4))
ROM_LOAD16_BYTE("136016-208.3hj", 0x008001, 0x002000, CRC(dab4066b) SHA1(dbb82df8e6de4e0f9f6e7ddd5f07618864fce8f9))
ROM_LOAD16_BYTE("136016-104.2k", 0x00C000, 0x002000, CRC(bf271e5c) SHA1(012edb947f1437932b9283e49d025a7794c45669))
ROM_LOAD16_BYTE("136016-109.3k", 0x00C001, 0x002000, CRC(d2894424) SHA1(5390025136b677b66d948c8cf6ea5e20203a4bae))
ROM_LOAD16_BYTE("136016-105.2l", 0x010000, 0x002000, CRC(13ec512c) SHA1(22a0395135b83ba47eacb5129f34fc97aa1b70a1))
ROM_LOAD16_BYTE("136016-110.3l", 0x010001, 0x002000, CRC(acb50363) SHA1(9efa9ca88efdd2d5e212bd537903892b67b4fe53))
/* AVG PROM */
ROM_REGION(0x100, REGION_PROMS, 0)
ROM_LOAD("136002-125.6h", 0x0000, 0x0100, CRC(5903af03) SHA1(24bc0366f394ad0ec486919212e38be0f08d0239))
ROM_END

ROM_START(quantum1)
ROM_REGION(0x14000, REGION_CPU1, 0)
ROM_LOAD16_BYTE("136016-101.2e", 0x000000, 0x002000, CRC(5af0bd5b) SHA1(f6e46fbebbf52294e78ae240fe2628c6b29b8dea))
ROM_LOAD16_BYTE("136016-106.3e", 0x000001, 0x002000, CRC(f9724666) SHA1(1bb073135029c92bef9afc9ccd910e0ab3302c8a))
ROM_LOAD16_BYTE("136016-102.2f", 0x004000, 0x002000, CRC(408d34f4) SHA1(9a30debd1240b9c103134701943c94d6b48b926d))
ROM_LOAD16_BYTE("136016-107.3f", 0x004001, 0x002000, CRC(63154484) SHA1(c098cdbc339c9ea291c4c4fb203c60b3284e894a))
ROM_LOAD16_BYTE("136016-103.2hj", 0x008000, 0x002000, CRC(948f228b) SHA1(878ac96173a793997cc88be469ec1ccdf833a7e8))
ROM_LOAD16_BYTE("136016-108.3hj", 0x008001, 0x002000, CRC(e4c48e4e) SHA1(caaf9d20741fcb961d590b634250a44a166cc33a))
ROM_LOAD16_BYTE("136016-104.2k", 0x00C000, 0x002000, CRC(bf271e5c) SHA1(012edb947f1437932b9283e49d025a7794c45669))
ROM_LOAD16_BYTE("136016-109.3k", 0x00C001, 0x002000, CRC(d2894424) SHA1(5390025136b677b66d948c8cf6ea5e20203a4bae))
ROM_LOAD16_BYTE("136016-105.2l", 0x010000, 0x002000, CRC(13ec512c) SHA1(22a0395135b83ba47eacb5129f34fc97aa1b70a1))
ROM_LOAD16_BYTE("136016-110.3l", 0x010001, 0x002000, CRC(acb50363) SHA1(9efa9ca88efdd2d5e212bd537903892b67b4fe53))
/* AVG PROM */
ROM_REGION(0x100, REGION_PROMS, 0)
ROM_LOAD("136002-125.6h", 0x0000, 0x0100, CRC(5903af03) SHA1(24bc0366f394ad0ec486919212e38be0f08d0239))
ROM_END

ROM_START(quantump)
ROM_REGION(0x14000, REGION_CPU1, 0)
ROM_LOAD16_BYTE("quantump.2e", 0x0000, 0x2000, CRC(176d73d3) SHA1(b887ee50af5db6f6d43cc6ba57451173f996dedc))
ROM_LOAD16_BYTE("quantump.3e", 0x0001, 0x2000, CRC(12fc631f) SHA1(327a44da897199536f43e5f792cb4a18d9055ac4))
ROM_LOAD16_BYTE("quantump.2f", 0x4000, 0x2000, CRC(b64fab48) SHA1(d5a77a367d4f652261c381e6bdd55c2175ace857))
ROM_LOAD16_BYTE("quantump.3f", 0x4001, 0x2000, CRC(a52a9433) SHA1(33787adb04864efebb04483353bbc96c966ec607))
ROM_LOAD16_BYTE("quantump.2h", 0x8000, 0x2000, CRC(5b29cba3) SHA1(e83b68907bc397994ed51a39dfa241430a0adb0c))
ROM_LOAD16_BYTE("quantump.3h", 0x8001, 0x2000, CRC(c64fc03a) SHA1(ab6cd710d01bc85432cc52021f27fd8f2a5e3168))
ROM_LOAD16_BYTE("quantump.2k", 0xc000, 0x2000, CRC(854f9c09) SHA1(d908b8c7f6837e511004cbd45a8883c6c7b155dd))
ROM_LOAD16_BYTE("quantump.3k", 0xc001, 0x2000, CRC(1aac576c) SHA1(28bdb5fcbd8cccc657d6e00ace3c083c21015564))
ROM_LOAD16_BYTE("quantump.2l", 0x10000, 0x2000, CRC(1285b5e7) SHA1(0e01e361da2d9cf1fac1896f8f44c4c2e75a3061))
ROM_LOAD16_BYTE("quantump.3l", 0x10001, 0x2000, CRC(e19de844) SHA1(cb4f9d80807b26d6b95405b2d830799984667f54))
/* AVG PROM */
ROM_REGION(0x100, REGION_PROMS, 0)
ROM_LOAD("136002-125.6h", 0x0000, 0x0100, CRC(5903af03) SHA1(24bc0366f394ad0ec486919212e38be0f08d0239))
ROM_END

// Quantum (Revision 1)
AAE_DRIVER_BEGIN(drv_quantum1, "quantum1", "Quantum (Revision 1)")
AAE_DRIVER_ROM(rom_quantum1)
AAE_DRIVER_FUNCS(&init_quantum, &run_quantum, &end_quantum)
AAE_DRIVER_INPUT(input_ports_quantum)
AAE_DRIVER_SAMPLES_NONE()
AAE_DRIVER_ART(quantumart)

AAE_DRIVER_CPUS(
	AAE_CPU_ENTRY(
		/*type*/     CPU_68000,
		/*freq*/     6048000,
		/*div*/      100,
		/*ipf*/      4,                  // 4 IRQs per 60 Hz frame = 240 Hz (see quantum_interrupt)
		/*int type*/ INT_TYPE_68K1,
		/*int cb*/   &quantum_interrupt,
		/*r8*/       QuantumReadByte,
		/*w8*/       QuantumWriteByte,
		/*pr*/       nullptr,
		/*pw*/       nullptr,
		/*r16*/      QuantumReadWord,
		/*w16*/      QuantumWriteWord
	),
	AAE_CPU_NONE_ENTRY(),
	AAE_CPU_NONE_ENTRY(),
	AAE_CPU_NONE_ENTRY()
)

AAE_DRIVER_VIDEO_CORE(60,DEFAULT_60HZ_VBLANK_DURATION, VIDEO_TYPE_VECTOR | VECTOR_USES_COLOR, ORIENTATION_ROTATE_90)
AAE_DRIVER_SCREEN(1024, 768, 0, 900, 0, 620)
AAE_DRIVER_RASTER_NONE()
AAE_DRIVER_HISCORE_NONE()
AAE_DRIVER_VECTORRAM(0x0, 0x2000)
AAE_DRIVER_NVRAM(generic_nvram_handler)
AAE_DRIVER_LAYOUT_NONE()
AAE_DRIVER_CLONE_OF("quantum")
AAE_DRIVER_END()

// Quantum (Revision 2)
AAE_DRIVER_BEGIN(drv_quantum, "quantum", "Quantum (Revision 2)")
AAE_DRIVER_ROM(rom_quantum)
AAE_DRIVER_FUNCS(&init_quantum, &run_quantum, &end_quantum)
AAE_DRIVER_INPUT(input_ports_quantum)
AAE_DRIVER_SAMPLES_NONE()
AAE_DRIVER_ART(quantumart)

AAE_DRIVER_CPUS(
	AAE_CPU_ENTRY(
		/*type*/     CPU_68000,
		/*freq*/     12096000 / 2,
		/*div*/      100,
		/*ipf*/      4,                  // 4 IRQs per 60 Hz frame = 240 Hz (see quantum_interrupt)
		/*int type*/ INT_TYPE_68K1,
		/*int cb*/   &quantum_interrupt,
		/*r8*/       QuantumReadByte,
		/*w8*/       QuantumWriteByte,
		/*pr*/       nullptr,
		/*pw*/       nullptr,
		/*r16*/      QuantumReadWord,
		/*w16*/      QuantumWriteWord
	),
	AAE_CPU_NONE_ENTRY(),
	AAE_CPU_NONE_ENTRY(),
	AAE_CPU_NONE_ENTRY()
)

AAE_DRIVER_VIDEO_CORE(60,DEFAULT_60HZ_VBLANK_DURATION, VIDEO_TYPE_VECTOR | VECTOR_USES_COLOR, ORIENTATION_ROTATE_270)
AAE_DRIVER_SCREEN(1024, 768, 0, 900, 0, 620)
AAE_DRIVER_RASTER_NONE()
AAE_DRIVER_HISCORE_NONE()
AAE_DRIVER_VECTORRAM(0x0, 0x2000)
AAE_DRIVER_NVRAM(generic_nvram_handler)
AAE_DRIVER_LAYOUT_NONE()
AAE_DRIVER_END()

// Quantum (Prototype)
AAE_DRIVER_BEGIN(drv_quantump, "quantump", "Quantum (Prototype)")
AAE_DRIVER_ROM(rom_quantump)
AAE_DRIVER_FUNCS(&init_quantum, &run_quantum, &end_quantum)
AAE_DRIVER_INPUT(input_ports_quantum)
AAE_DRIVER_SAMPLES_NONE()
AAE_DRIVER_ART(quantumart)

AAE_DRIVER_CPUS(
	AAE_CPU_ENTRY(
		/*type*/     CPU_68000,
		/*freq*/     6048000,
		/*div*/      100,
		/*ipf*/      4,                  // 4 IRQs per 60 Hz frame = 240 Hz (see quantum_interrupt)
		/*int type*/ INT_TYPE_68K1,
		/*int cb*/   &quantum_interrupt,
		/*r8*/       QuantumReadByte,
		/*w8*/       QuantumWriteByte,
		/*pr*/       nullptr,
		/*pw*/       nullptr,
		/*r16*/      QuantumReadWord,
		/*w16*/      QuantumWriteWord
	),
	AAE_CPU_NONE_ENTRY(),
	AAE_CPU_NONE_ENTRY(),
	AAE_CPU_NONE_ENTRY()
)

AAE_DRIVER_VIDEO_CORE(60,DEFAULT_60HZ_VBLANK_DURATION, VIDEO_TYPE_VECTOR | VECTOR_USES_COLOR, ORIENTATION_ROTATE_270)
AAE_DRIVER_SCREEN(1024, 768, 0, 900, 0, 620)
AAE_DRIVER_RASTER_NONE()
AAE_DRIVER_HISCORE_NONE()
AAE_DRIVER_VECTORRAM(0x0, 0x2000)
AAE_DRIVER_NVRAM(generic_nvram_handler)
AAE_DRIVER_LAYOUT_NONE()
AAE_DRIVER_CLONE_OF("quantum")
AAE_DRIVER_END()
AAE_REGISTER_DRIVER(drv_quantum1)
AAE_REGISTER_DRIVER(drv_quantum)
AAE_REGISTER_DRIVER(drv_quantump)