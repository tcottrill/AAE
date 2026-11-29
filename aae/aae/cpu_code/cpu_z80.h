// -----------------------------------------------------------------------------
// AAE (Another Arcade Emulator) - Z80 CPU Core
//
// This file is part of the AAE project and is released under The Unlicense.
// You are free to use, modify, and distribute this software without restriction.
// See <http://unlicense.org/> for details.
//
// Origins and Contributions:
//   - Original Zilog Z80 emulator by Edward Massey (1997), ported to C by Jeff Mitchell.
//   - Based on and API-compatible with Neil Bradley's MZ80 for legacy ports.
//   - Revisions and fixes by EAM (1997), including Time Pilot and Gyruss fixes.
//   - Modern C++ refactor, cycle-accurate execution, and additional features by TC (2015-2025)
//     for integration with the AAE emulator.
//   - Additional guidance and documentation provided by ChatGPT.
//   - References and improvements adapted from OldSpark (Vedder Bruno) and Superzazu Z80.
//
// This version passes Zexdoc testing, supports profiling and debugging, and remains
// compatible with MAME-derived and AAE-specific codebases while retaining accurate timing.
// -----------------------------------------------------------------------------

// Revisions continued for AAE by myself:

// 091519 Found this older CMZ80 code from Retrocade and converted it to a class. I wanted to use it since it was already compatible with my code.
// Time passes, life happens.
// 090124 Discovered it had a few issues (All repeat commands were in a while loop causing cycle counting issues, especially LDIR and cycle counts and decided to revamp and test what I could)
// 090924 Removed extra cycles commands. Why does removing the cycle counting in LDIR seem to resolve the ship speed issue in omegarace
// 091124 Revised the IRQ NMI code, simple IRQ Hold added, need to revise and make better. Makes Omega Race work properly
// 091424 added the ability to get last opcode for the sega vector encryption
// 091124 LDI/R Command fixed (Increment AFTER!!) , revised all repeat commands
// 091424 added the ability to get last opcode for the Sega vector encryption
// 092724 Added DAA Calculation so the Marat table could be dropped
// 092824 Removed all tables except parity and flags, made them static. Verified with Zexdoc, still issues with aloup tests but all add,sub,bit, etc calculations pass.
// 092924 Regression tested code with pacman, bosconian, galaga, space invaders, omega race and sega vector games, no obvious issues found
// 092924 Added missing mz80ClearPendingInterrupt() since I changed the interrupt handling
// 092924 Reorganized Public and Private members
// 093024 Moved interupt addresses back to public, added irq vector to int mode zero. Doscovered it still will not run rally x. :( 
// 100124 Revised Mode 0 interrupt code to use the correct IRQ vector, fixes Rally X. Still needs further work for other jump/call addresses
// 100924 Revised cpu halt handling to work properly with interleaving and count cycles. Main loop needs a major re-org
// 101624 Added fancy shifting method to IRQ Mode Zero to get the Rst jump location. 
// 110124 Discovered TacScan randomly resetting in level 2, very difficult to troubleshoot. 
// 110224 Rewrote the inc, dec, bit, cp, sub, sbc and adc routines using Vedder Bruno's z80 from the c++ emulator OldSpark as a guide.
// 110224 Now passes all Zexdoc tests. 
// 110324 Fixed and issue where flags were being set on 0xdb (In A,n). This was my fault, removed the offending line of code.
// 110424 Completely rewrote the main exec loop ala Superzazu. It's a lot cleaner to me. 
// 110424 Added address Rbit7 save code from OldSpark EMU (Vedder Bruno)
// 110424 Updated the Previous PC code and verified. Rewrote the Program Counter handler code, first pass. 
// 110524 Invalidating the Previous Program counter after an interrupt, setting it to -1; and trapping it like in M.A.M.E (tm) fixed the decryption issue in Tacscan. 
// 110524 LD A,nn Instructions after an interrupt are not decrypted. 
// 011024 Corrected R Register handling ala Superzazu
// 062925 Corrected iff delay after EI
// 08/24/25 Changed ImmedByte and ImmedWord to always go through handlers, this fixes memory banking.
// corrected the cycle timing typo on LDIR , 0x16 vs 16, oops. 
// added an RTI hook for daily chained devices and corrected RTI instruction handling.  
// consolidated both m_fPendingInterrupt and pending_int to m_irq_line, I am still doing irq_hold only, if
// something needs irq_strobe, I'll adjust eventually. 
// 8/26/25 Fixed not adding the cycles taken during interrupt correctly to the cycle total. 
// This code STILL does not meet ZexDoc for cycle counts (all functions pass), it runs over by ~38000 very frustrating and I can't find the bug.
// 9/12/25 Finally fixed the DD and FD opcode cycle counting. Now passes all ZexDoc, finally!!.
// 03/04/26  Added a function callback and made changes to support Z80 daisy chaining for Cosmic Chasm.
// This doesn't affect the normal usage.
// 11/29/26 Added wait states: set_wait_states(mem, m1) adds extra T-states to every memory cycle (opcode fetch, operand,
// read, write; not I/O or interrupt acknowledge) and includes them in the cycles mz80step()/mz80exec() return.
// Default is 0,0 so nothing changes for the other drivers. The Sega G80 vector games use 2,2 with the Z80 at 15.46848 MHz / 4.
// Not-taken JR/JP/CALL now count the operand bytes they step over as memory cycles (SkipOperand), and HALT counts
// its NOP fetch, both for the wait states only. Opcode fetches go through FetchOpcode() so M1 can be charged separately.
// 
//Most of my code verification is with:
//[superzazu / z80](https://github.com/superzazu/z80)

/*
Notes:

Add interrupt pulse instead of just hold. So far everything I have tested doesn't seem to care. 

Currently any undocumented behavior is not emulated. (X and Y flags and undocumented opcodes). 

*/


#ifndef	_MZ80_H_
#define	_MZ80_H_

#pragma once

// REMOVE below if not needed for your code. 
#undef int8_t
#undef uint8_t
#undef int16_t
#undef uint16_t
#undef int32_t
#undef uint32_t
#undef intptr_t
#undef uintptr_t
#undef int64_t
#undef uint64_t
/////////////////////////////////////////////

#include <cstdint>
#include <functional>  // <-- required for std::function
#include "deftypes.h"

enum
{
	C_FLAG = 0x01,
	N_FLAG = 0x02,
	V_FLAG = 0x04, //P_FLAG Parity
	X_FLAG = 0x08,
	H_FLAG = 0x10,
	Y_FLAG = 0x20,
	Z_FLAG = 0x40,
	S_FLAG = 0x80
};

class cpu_z80
{
public:

	//Pointer to the handler structures
	MemoryReadByte* z80MemoryRead = nullptr;
	MemoryWriteByte* z80MemoryWrite = nullptr;
	z80PortRead* z80IoRead = nullptr;
	z80PortWrite* z80IoWrite = nullptr;
	
	//Fix, these need accessors.
	uint16_t z80intAddr = 0x38;
	uint16_t z80nmiAddr = 0x66;

	//PC Manipulations
	uint16_t GetPC();
	int GetPPC();
	void SetPC(uint16_t wAddr);
	void AdjustPC(int8_t cb);

	// BC register pair. Needed by the Astrocade sound block transfer (reg 8),
	// where the hardware latches the Z80 B register during OTIR to select the
	// target sound register (B rides the upper address bus on real hardware).
	uint16_t GetBC();

	UINT8	mz80GetMemory(uint16_t addr);
	void	mz80PutMemory(uint16_t addr, uint8_t byte);
	uint8_t In(uint8_t bPort);
	uint8_t InRaw(uint8_t bPort); //TODO : Remove this
	void    Out(uint8_t bPort, uint8_t bVal);
	void    MemWriteWord(UINT16 wAddr, UINT16 wVal);
	void    MemWriteByte(UINT16 wAddr, UINT8 bVal);
	UINT8   MemReadByte(UINT16 wAddr);
	UINT16  MemReadWord(UINT16 wAddr);

	//Main Routines
	unsigned mz80step();
	unsigned long int mz80exec(unsigned long int cCyclesArg);
	// Latches the INT line + vector; dispatched at the next instruction
	// boundary inside mz80step() (see cpu_z80.cpp for why).
	UINT32 mz80int(UINT32 bVal);
	UINT32 mz80nmi(void);
	void   mz80reset();
	UINT32 mz80GetElapsedTicks(UINT32 dwClearIt);
	void   mz80ReleaseTimeslice();
	void   mz80ClearPendingInterrupt();

	// Assert the INT line without attempting immediate dispatch.
	// Use when a peripheral wants to signal an interrupt but the vector
	// should be fetched lazily via int_ack_fn rather than right now.
	// mz80step() will pick it up on the next execution cycle.
	void   mz80AssertInt() { m_irq_line = true; }

	// Point instruction-stream fetches (opcodes, immediate operands, index
	// displacements -- everything ImmedByte/ImmedWord pull) at a separate
	// 64K buffer, leaving plain data reads on the normal handler tables.
	// AAE equivalent of MAME's memory_set_opcode_base; call through
	// memory_set_opcode_base() in cpu_control, not directly.
	//
	// This is how the Kural protection patches in Make Trax / Crush Roller
	// stay invisible to the game's own power-on ROM checksum: the patched
	// bytes exist only in the fetch buffer, so the checksum -- an ordinary
	// data read -- still sees the untouched ROM.
	//
	// The buffer is a snapshot: writes to guest RAM are NOT mirrored into it,
	// so this is only safe for CPUs that never execute out of RAM (same
	// constraint MAME's opcode base carries). Pass nullptr to go back to
	// fetching through the memory handlers.
	void   set_opcode_base(uint8_t* base) { m_opcode_base = base; }

	// Wait states: extra T-states the board's WAIT generator adds to every
	// memory cycle (MREQ low, not refresh). 'mem' is charged for each memory
	// read, write and operand fetch; 'm1' for each opcode fetch (the first
	// byte, the opcode after each CB/DD/ED/FD prefix, and every HALT NOP).
	// I/O and interrupt acknowledge cycles are not charged. The extra cycles
	// are part of what mz80step()/mz80exec() return. Default 0,0: none.
	// Sega G80: 2,2 at 15.46848 MHz / 4 (MAME segag80v.cpp init_waitstates,
	// MiSTer segag80v_cpu.sv). Call through cpu_set_wait_states() in
	// cpu_control, not directly.
	void   set_wait_states(int mem, int m1) { m_wait_mem = mem; m_wait_m1 = m1; }
	// The wait-state cycles in the last mz80step()'s return value.
	int    last_wait_cycles() const { return m_wait_acc; }

	std::function<void()> reti_hook;  // optional: notify external daisy-chained device on RETI

	// Optional callback invoked at the moment IM2 actually takes an interrupt
	// (IFF1=1, CPU is ready to dispatch). If set, IM2 calls this to get the
	// live interrupt vector from the daisy chain, instead of using the
	// pre-stored irq_vector. This ensures irq_ack() -- which advances the
	// CTC channel from INT to IEO -- only fires when the CPU is genuinely
	// ready, preventing premature IEO state that would cause subsequent
	// interrupts to be silently dropped while the first ISR has not yet
	// executed RETI. If not set, IM2 falls back to irq_vector as before,
	// preserving full backward compatibility with all existing drivers.
	// Returns the 8-bit vector byte, or -1 if nothing is pending.
	std::function<int()> int_ack_fn;

	cpu_z80(uint8_t* MEM, MemoryReadByte* read_mem, MemoryWriteByte* write_mem, z80PortRead* port_read, z80PortWrite* port_write, uint16_t addr, int num);
	~cpu_z80();

private:

	    union {
			uint16_t m_regAF;
			struct {
				uint8_t m_regF;
				uint8_t m_regA;
			} regAFs;
		} regAF;
	#define m_regAF regAF.m_regAF
	#define m_regF regAF.regAFs.m_regF
	#define m_regA regAF.regAFs.m_regA

		union {
			uint16_t m_regBC;
			struct {
				uint8_t m_regC;
				uint8_t m_regB;
			} regBCs;
		} regBC;
	#define m_regBC regBC.m_regBC
	#define m_regB regBC.regBCs.m_regB
	#define m_regC regBC.regBCs.m_regC

		union {
			uint16_t m_regDE;
			struct {
				uint8_t m_regE;
				uint8_t m_regD;
			} regDEs;
		} regDE;
	#define m_regDE regDE.m_regDE
	#define m_regD regDE.regDEs.m_regD
	#define m_regE regDE.regDEs.m_regE

		union {
			uint16_t m_regHL;
			struct {
				uint8_t m_regL;
				uint8_t m_regH;
			} regHLs;
		} regHL;
	#define m_regHL regHL.m_regHL
	#define m_regH regHL.regHLs.m_regH
	#define m_regL regHL.regHLs.m_regL

		union {
			uint16_t m_regIX;
			struct {
				uint8_t m_regIXl;
				uint8_t m_regIXh;
			} regIXs;
		} regIX;
	#define m_regIX regIX.m_regIX
	#define m_regIXl regIX.regIXs.m_regIXl
	#define m_regIXh regIX.regIXs.m_regIXh

		union {
			uint16_t m_regIY;
			struct {
				uint8_t m_regIYl;
				uint8_t m_regIYh;
			} regIYs;
		} regIY;
	#define m_regIY regIY.m_regIY
	#define m_regIYl regIY.regIYs.m_regIYl
	#define m_regIYh regIY.regIYs.m_regIYh



	uint8_t* m_rgbStack;			// takes place of the SP register
	uint8_t* m_rgbMemory;			// direct access to memory buffer (RAM)
	uint8_t* m_rgbStackBase;
	// Separate instruction-fetch buffer; null means fetch through the normal
	// memory handlers. See set_opcode_base().
	uint8_t* m_opcode_base = nullptr;
	// Wait states (set_wait_states): per memory cycle, per opcode fetch, and
	// the total collected during the instruction mz80step() is running.
	int m_wait_mem = 0;
	int m_wait_m1 = 0;
	int m_wait_acc = 0;
	int cCycles;

	uint16_t z80pc;
	int z80ppc; // -1 while dispatching NMI/IRQ (no current instruction)
	uint8_t m_regR;
	uint8_t m_regI;

	int m_iff1, m_iff2;
	bool m_fHalt;
	int m_nIM;
	// External INT line (level). Asserted by devices; CPU clears it when taken.
	bool m_irq_line = false;
	// NMI edge latch. mz80nmi() only sets this; the dispatch (push + jump to
	// 0x66) happens inside mz80step() at the next instruction boundary, in
	// THIS CPU's execution context. Dispatching directly from mz80nmi() is
	// wrong when the caller is another CPU's handler (cpu_do_int_imm): the
	// return-address push routes through MWA_RAM, which indexes memory by the
	// global active_cpu -- the push lands in the OTHER CPU's memory and RETN
	// later pops a stale value (Cosmic Chasm's sound CPU died exactly here).
	bool m_nmi_pending = false;
	bool debug = false;
	uint8_t iff_delay;
	// Contains the irq vector. 
	uint16_t irq_vector; 
	/* Use to store bit 7 of R  */
	//uint8_t Rbit7;

	uint16_t m_regAF2;
	uint16_t m_regBC2;
	uint16_t m_regDE2;
	uint16_t m_regHL2;
	
	UINT32 dwElapsedTicks;
	//Memory Accessors
	uint8_t ImmedByte();
	UINT16 ImmedWord();
	uint8_t FetchOpcode();        // ImmedByte as an M1 cycle (wait states)
	void    SkipOperand(int n);   // step PC over n operand bytes the Z80 still reads

	int cpu_num;


	unsigned exec_opcode(uint8_t bOpcode);
	UINT32 mz80int_dispatch();   // in-context INT dispatch (mz80step only)
	void Push(uint16_t wArg);
	uint16_t Pop();
	uint16_t GetSP();
	void SetSP(uint16_t wAddr);
		
	//Utils
	void swap(uint16_t& b1, uint16_t& b2);

	//Opcodes
	int Ret0(int f);
	int Ret1(int f);
	// Math
	void Add_1(uint8_t bArg);
	void Adc_1(uint8_t bArg);
	void Sub_1(uint8_t bArg);
	void Sbc_1(uint8_t bArg);
	uint16_t Adc_2(uint16_t wArg1, uint16_t wArg2);
	uint16_t Sbc_2(uint16_t wArg1, uint16_t wArg2);
	uint16_t Add_2(uint16_t wArg1, uint16_t wArg2);
	//
	void And(uint8_t bArg);
	void Or(uint8_t bArg);
	void Xor(uint8_t bArg);
	void Cp(uint8_t bArg);
	uint8_t Inc(uint8_t bArg);
	uint8_t Dec(uint8_t bArg);
	uint8_t Set(uint8_t bArg, int nBit);
	uint8_t Res(uint8_t bArg, int nBit);
	void Bit(uint8_t bArg, uint8_t nBit);
	//Rotate
	uint8_t Rlc(uint8_t bArg);
	uint8_t Rrc(uint8_t bArg);
	uint8_t Rl(uint8_t bArg);
	uint8_t Rr(uint8_t bArg);
	uint8_t Sll(uint8_t bArg);
	uint8_t Srl(uint8_t bArg);
	uint8_t Sla(uint8_t bArg);
	uint8_t Sra(uint8_t bArg);
	void Rlca();
	void Rrca();
	void Rla();
	void Rra();
	//Flow Control
	int Jr0(int f);
	int Jr1(int f);
	int Call0(int f);
	int Call1(int f);
	int Jp0(int f);
	int Jp1(int f);
	void Rst(uint16_t wAddr);
	//Prefixed Opcodes
	int HandleDDCB();
	int HandleFDCB();
	int HandleFD();
	uint16_t IndirectIY();
	int Ei();
	void Di();
	void HandleED();
	int HandleDD();
	uint16_t IndirectIX();
	void Exx();
	int HandleCB();
	void Daa();
	void IncR();
};

#endif	// _MZ80_H_
