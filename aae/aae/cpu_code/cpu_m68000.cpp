#include "cpu_m68000.h"
#include <cstring>

// Logging: in the AAE build use the engine logger (aae\system\util\sys_log.h).
// In the standalone test build define CPU_M68000_NO_AAE_LOG to stub it out (a test may
// define its own LOG_INFO / LOG_DEBUG first to count the lines).
#if defined(CPU_M68000_NO_AAE_LOG)
#ifndef LOG_INFO
#define LOG_INFO(...)  ((void)0)
#endif
#ifndef LOG_DEBUG
#define LOG_DEBUG(...) ((void)0)
#endif
#define timer_update(c, n) ((void)0)   // standalone test build: no AAE timer subsystem
#else
#include "sys_log.h"    // Log::write / LOG_INFO / LOG_DEBUG
#include "timer.h"      // timer_update -- the core drives the AAE timer itself
#endif

// Unhandled-memory traces go to the DEBUG level so they don't flood the Info log.
// (call Log::setLevel(Log::Level::Debug) to see them.)
#define M68K_LOG(...) LOG_DEBUG(__VA_ARGS__)

#if defined(_MSC_VER)
#define M68K_FORCEINLINE __forceinline
#define M68K_NOINLINE __declspec(noinline)
#else
#define M68K_FORCEINLINE inline __attribute__((always_inline))
#define M68K_NOINLINE __attribute__((noinline))
#endif

#define AAE_READ_BYTE(B,A)  ((B)[(A)^1])
#define AAE_READ_WORD(B,A)  ((((B)[(A)+1])<<8) | (B)[(A)])
#define AAE_WRITE_BYTE(B,A,V) (B)[(A)^1]=(uint8_t)((V)&0xff)
#define AAE_WRITE_WORD(B,A,V) do{ (B)[(A)+1]=(uint8_t)(((V)>>8)&0xff); (B)[(A)]=(uint8_t)((V)&0xff);}while(0)

// Forward declarations for opcode handlers referenced by build_optable().
static void op_illegal(cpu_m68000*);
static void op_trap(cpu_m68000*);
static void op_rte(cpu_m68000*);
static void op_move(cpu_m68000*);
static void op_movea(cpu_m68000*);
static void op_lea(cpu_m68000*);
static void op_add(cpu_m68000*);
static void op_sub(cpu_m68000*);
static void op_bcc(cpu_m68000*);
static void op_nop(cpu_m68000*);
static void op_rts(cpu_m68000*);
static void op_neg(cpu_m68000*);
static void op_not(cpu_m68000*);
static void op_clr(cpu_m68000*);
static void op_tst(cpu_m68000*);
static void op_or(cpu_m68000*);
static void op_and(cpu_m68000*);
static void op_cmpeor(cpu_m68000*);
static void op_imm0(cpu_m68000*);
static void op_5(cpu_m68000*);
static void op_moveq(cpu_m68000*);
static void move_fault_flags(cpu_m68000*, uint32_t v, int size, int smode, int sreg, int dmode, int dreg);
static void op_E(cpu_m68000*);
static void op_4(cpu_m68000*);

// Opcode dispatch table, indexed by the 16-bit opcode word. Filled once by
// build_optable(); the handlers decode the operands from 'ir' themselves.
static cpuop_func s_optable[65536];

static void build_optable()
{
	for (uint32_t i = 0; i < 65536; ++i) {
		const uint16_t op = (uint16_t)i;
		cpuop_func f = op_illegal;
		switch (op >> 12) {
		case 0x0: f = op_imm0; break;
		case 0x1: case 0x2: case 0x3:
			f = (((op >> 6) & 7) == 1) ? op_movea : op_move;   // byte MOVEA (line 1) also goes to op_movea
			break;
		case 0x4:
			if (op == 0x4E71)                    f = op_nop;
			else if (op == 0x4E73)               f = op_rte;
			else if (op == 0x4E75)               f = op_rts;
			else if ((op & 0xFFF0) == 0x4E40)    f = op_trap;
			else if ((op & 0xF1C0) == 0x41C0)    f = op_lea;
			else {
				f = op_4;
				if (((op >> 6) & 3) != 3) {      // size bits 7-6 must not be 3
					switch (op & 0xFF00) {
					case 0x4200: f = op_clr; break;
					case 0x4400: f = op_neg; break;
					case 0x4600: f = op_not; break;
					case 0x4A00: f = op_tst; break;
					default: break;
					}
				}
			}
			break;
		case 0x5: f = op_5; break;
		case 0x6: f = op_bcc; break;
		case 0x7: f = op_moveq; break;
		case 0x8: f = op_or; break;
		case 0x9: f = op_sub; break;
		case 0xB: f = op_cmpeor; break;
		case 0xC: f = op_and; break;
		case 0xD: f = op_add; break;
		case 0xE: f = op_E; break;
		default: break;                          // lines A and F: op_illegal
		}
		s_optable[i] = f;
	}
}

// -----------------------------------------------------------------------------
// Base-cycle table (MC68000)
//
// Source: Motorola M68000 User's Manual, Section 8 (M68000 UM Tables 8-1 .. 8-14), with the
// settled values recorded in the project's timing design notes. s_cycles[op] is
// the static part of the instruction time: instruction time plus effective-
// address time. Left OUT of the table (charged at run time): MOVEM 4n/8n, register
// shift 2n, MULU/MULS 2n, divide value dependence, Bcc/DBcc/Scc outcome
// differences, and exception costs. Opcodes whose dispatch entry is op_illegal
// (lines A and F) get 0; every other opcode gets a nonzero time.
//
// build_cycles() decodes the opcode fields the same way the handlers do, so an
// encoding a handler executes gets the time of the rule its fields match, even
// where the encoding is not valid 68000 code. A 68010 table can be added beside
// this one (own array and builder) without touching it.
// -----------------------------------------------------------------------------
static uint8_t s_cycles[65536];

// Raises an exception from inside an instruction. exec() has already charged the
// instruction's table time; the manual gives the exception's own total (M68000 UM Table 8-14
// group 1/2 exception times), so take the table time back and charge only that total.
// Illegal / line A / line F / privilege violation: the instruction never executes, so it is
// not traced. TRAP, TRAPV, CHK and divide by zero keep the pending trace: the chip takes the
// trace exception after their own (M68000 UM 6.3.8, multiple exceptions).
static void raise_exc(cpu_m68000* c, int vector, int total)
{
	if (vector == 4 || vector == 8 || vector == 10 || vector == 11) c->trace_pending = false;
	c->cycles_left += s_cycles[c->ir];
	c->take_exception(vector, total);
}

static inline int popcount16(uint32_t v)
{
	v &= 0xFFFF;
	int n = 0;
	while (v) { v &= v - 1; ++n; }
	return n;
}

// M68000 UM Table 8-1: effective address calculation time. Dn, An and any
// mode/register pair the table lacks count as 0.
static int ea_time(int mode, int reg, bool is_long)
{
	switch (mode) {
	case 2: case 3: return is_long ? 8 : 4;                    // (An), (An)+
	case 4:         return is_long ? 10 : 6;                   // -(An)
	case 5:         return is_long ? 12 : 8;                   // d(An)
	case 6:         return is_long ? 14 : 10;                  // d(An,ix)
	case 7:
		switch (reg) {
		case 0: return is_long ? 12 : 8;                       // abs.W
		case 1: return is_long ? 16 : 12;                      // abs.L
		case 2: return is_long ? 12 : 8;                       // d(PC)
		case 3: return is_long ? 14 : 10;                      // d(PC,ix)
		case 4: return is_long ? 8 : 4;                        // #imm
		}
		return 0;
	}
	return 0;                                                  // Dn, An
}

// M68000 UM Tables 8-2/8-3: MOVE destination extra time over the 4-cycle base.
// M68000 UM Table 8-2/8-3 charge -(An) like (An) as a destination (not the M68000 UM Table 8-1 time).
static int move_dest_time(int mode, int reg, bool is_long)
{
	switch (mode) {
	case 2: case 3: case 4: return is_long ? 8 : 4;
	case 5:                 return is_long ? 12 : 8;
	case 6:                 return is_long ? 14 : 10;
	case 7:
		if (reg == 0) return is_long ? 12 : 8;
		if (reg == 1) return is_long ? 16 : 12;
		break;
	}
	return 0;                                                  // Dn, An, mode 7 reg 2-7: unknown, counted as 0
}

// M68000 UM Table 8-10 columns: (An) (An)+ -(An) d(An) d(An,ix) abs.W abs.L d(PC) d(PC,ix).
// -1 marks a mode the manual leaves blank; those (and Dn/An/#imm) use the (An) column.
static int ctl_time(int mode, int reg, const int (&t)[9])
{
	int idx = -1;
	switch (mode) {
	case 2: idx = 0; break;
	case 3: idx = 1; break;
	case 4: idx = 2; break;
	case 5: idx = 3; break;
	case 6: idx = 4; break;
	case 7: if (reg <= 3) idx = 5 + reg; break;
	}
	const int v = (idx >= 0) ? t[idx] : -1;
	return (v >= 0) ? v : t[0];
}
static const int k_t_jmp[9]    = { 8, -1, -1, 10, 14, 10, 12, 10, 14 };
static const int k_t_jsr[9]    = { 16, -1, -1, 18, 22, 18, 20, 18, 22 };
static const int k_t_lea[9]    = { 4, -1, -1, 8, 12, 8, 12, 8, 12 };
static const int k_t_pea[9]    = { 12, -1, -1, 16, 20, 16, 20, 16, 20 };
static const int k_t_movem_mr[9] = { 12, 12, -1, 16, 18, 16, 20, 16, 18 };   // memory -> registers (word and long bases)
static const int k_t_movem_rm[9] = { 8, -1, 8, 12, 14, 12, 16, -1, -1 };     // registers -> memory

static inline bool is_reg_or_imm(int mode, int reg) { return mode <= 1 || (mode == 7 && reg == 4); }

// ADD/SUB/AND/OR <ea>,Dn (M68000 UM Table 8-4): B/W 4+EA; L 6+EA, 8+EA for a register or immediate source (note **).
static int alu_ea_dn(int mode, int reg, int size)
{
	if (size != 2) return 4 + ea_time(mode, reg, false);
	return (is_reg_or_imm(mode, reg) ? 8 : 6) + ea_time(mode, reg, true);
}
// ADDA/SUBA (M68000 UM Table 8-4): W 8+EA; L as alu_ea_dn.
static int alu_ea_an(int mode, int reg, bool is_long)
{
	return is_long ? alu_ea_dn(mode, reg, 2) : 8 + ea_time(mode, reg, false);
}
// Single-operand register/memory forms (M68000 UM Table 8-6): CLR/NEG/NEGX/NOT.
static int unary_time(int mode, int reg, int size)
{
	if (mode == 0) return size == 2 ? 6 : 4;
	return (size == 2 ? 12 : 8) + ea_time(mode, reg, size == 2);
}

// Line 0: immediate ALU, bit operations, MOVEP, ORI/ANDI/EORI to CCR/SR.
static int cyc_line0(uint16_t w)
{
	const int op = (w >> 9) & 7, size = (w >> 6) & 3, mode = (w >> 3) & 7, reg = w & 7;
	if (w & 0x0100) {
		if (mode == 1) return ((w >> 6) & 1) ? 24 : 16;        // MOVEP (M68000 UM Table 8-13): W 16, L 24
		const int type = (w >> 6) & 3;                         // 0 BTST, 1 BCHG, 2 BCLR, 3 BSET (dynamic, M68000 UM Table 8-8)
		// BCHG/BSET 8 and BCLR 10 are the manual maximum (bit >= 16); do_bitop gives 2 back when the bit number mod 32 is below 16 (SingleStepTests data; not checkable statically in fx68k).
		if (mode == 0) return type == 0 ? 6 : (type == 2 ? 10 : 8);
		if (type == 0 && mode == 7 && reg == 4) return 10;     // BTST Dn,#imm: 10 per the SingleStepTests data (not checkable statically in fx68k); the formula 4 + ea_time gives 8
		return (type == 0 ? 4 : 8) + ea_time(mode, reg, false);
	}
	if (op == 4) {                                             // static bit operation (M68000 UM Table 8-8)
		const int type = (w >> 6) & 3;
		// Dn forms: BCHG/BSET 12 and BCLR 14 are the manual maximum (bit >= 16); do_bitop gives 2 back when bit mod 32 is below 16 (SingleStepTests data; not checkable statically in fx68k).
		if (mode == 0) return type == 0 ? 10 : (type == 2 ? 14 : 12);
		return (type == 0 ? 8 : 12) + ea_time(mode, reg, false);
	}
	if (op == 7) return 4;                                     // rejected at run time (op_illegal)
	if (mode == 7 && reg == 4 && (op == 0 || op == 1 || op == 5)) return 20;   // ORI/ANDI/EORI to CCR/SR (M68000 UM Table 8-12)
	if (size == 3) return 4;                                   // rejected at run time (op_illegal)
	const bool L = (size == 2);
	if (op == 6) {                                             // CMPI (M68000 UM Table 8-5)
		if (mode == 0) return L ? 14 : 8;
		return (L ? 12 : 8) + ea_time(mode, reg, L);
	}
	if (mode == 0) return L ? 16 : 8;                           // ANDI.L #,Dn: 16 per the SingleStepTests data (not checkable statically in fx68k), same as ORI/EORI/ADDI/SUBI.L; the manual (Table 8-5) prints 14
	return (L ? 20 : 12) + ea_time(mode, reg, L);              // ORI/ANDI/SUBI/ADDI/EORI to memory
}

// Lines 1-3: MOVE and MOVEA (M68000 UM Tables 8-2, 8-3).
static int cyc_move(uint16_t w)
{
	const int ssz = (w >> 12) & 3;
	const int smode = (w >> 3) & 7, sreg = w & 7, dmode = (w >> 6) & 7, dreg = (w >> 9) & 7;
	if (dmode == 1) {                                          // MOVEA (the handler runs line 1 as long)
		const bool L = (ssz != 3);
		return 4 + ea_time(smode, sreg, L);
	}
	const bool L = (ssz == 2);
	return 4 + ea_time(smode, sreg, L) + move_dest_time(dmode, dreg, L);
}

// Line 4: miscellaneous, in the order the handlers test them.
static int cyc_line4(uint16_t w)
{
	const int mode = (w >> 3) & 7, reg = w & 7, size = (w >> 6) & 3;
	if (w == 0x4E71) return 4;                                 // NOP
	if (w == 0x4E73) return 20;                                // RTE
	if (w == 0x4E75) return 16;                                // RTS
	if ((w & 0xFFF0) == 0x4E40) return 4;                      // TRAP #n: exception charges the total at run time
	if ((w & 0xF1C0) == 0x41C0) return ctl_time(mode, reg, k_t_lea);
	if (size != 3) {
		switch (w & 0xFF00) {
		case 0x4200: case 0x4400: case 0x4600:                 // CLR / NEG / NOT
			return unary_time(mode, reg, size);
		case 0x4A00:                                           // TST: 4 + EA (M68000 UM Table 8-6)
			return 4 + (mode == 0 ? 0 : ea_time(mode, reg, size == 2));
		}
	}
	switch (w) {
	case 0x4E70: return 132;                                   // RESET
	case 0x4E72: return 4;                                     // STOP
	case 0x4E76: return 4;                                     // TRAPV, no trap
	case 0x4E77: return 20;                                    // RTR
	case 0x4AFC: return 4;                                     // ILLEGAL: rejected at run time
	}
	if ((w & 0xFFF8) == 0x4E50) return 16;                     // LINK
	if ((w & 0xFFF8) == 0x4E58) return 12;                     // UNLK
	if ((w & 0xFFF8) == 0x4E60) return 4;                      // MOVE An,USP
	if ((w & 0xFFF8) == 0x4E68) return 4;                      // MOVE USP,An
	if ((w & 0xFFC0) == 0x4EC0) return ctl_time(mode, reg, k_t_jmp);
	if ((w & 0xFFC0) == 0x4E80) return ctl_time(mode, reg, k_t_jsr);
	if ((w & 0xF1C0) == 0x4180) return 10 + ea_time(mode, reg, false);          // CHK, no trap
	if ((w & 0xFFC0) == 0x40C0) return mode == 0 ? 6 : 8 + ea_time(mode, reg, false);   // MOVE from SR
	if ((w & 0xFFC0) == 0x44C0) return 12 + ea_time(mode, reg, false);          // MOVE to CCR
	if ((w & 0xFFC0) == 0x46C0) return 12 + ea_time(mode, reg, false);          // MOVE to SR
	if ((w & 0xFF00) == 0x4000 && size != 3) return unary_time(mode, reg, size);   // NEGX
	if ((w & 0xFFC0) == 0x4800) return mode == 0 ? 6 : 8 + ea_time(mode, reg, false);   // NBCD
	if ((w & 0xFFF8) == 0x4840) return 4;                      // SWAP
	if ((w & 0xFFC0) == 0x4840) return ctl_time(mode, reg, k_t_pea);
	if ((w & 0xFFF8) == 0x4880) return 4;                      // EXT.W
	if ((w & 0xFFF8) == 0x48C0) return 4;                      // EXT.L
	if ((w & 0xFB80) == 0x4880)                                // MOVEM: base only, 4n/8n added at run time
		return ctl_time(mode, reg, ((w >> 10) & 1) ? k_t_movem_mr : k_t_movem_rm);
	if ((w & 0xFFC0) == 0x4AC0) return mode == 0 ? 4 : 10 + ea_time(mode, reg, false);   // TAS: 10 = prefetch 4 + idle 2 + write 4; the read of the read-modify-write cycle is the EA time (the manual prints 14 + EA)
	return 4;                                                  // fall-through: rejected at run time
}

// Line 5: ADDQ/SUBQ, Scc, DBcc.
static int cyc_line5(uint16_t w)
{
	const int size = (w >> 6) & 3, mode = (w >> 3) & 7, reg = w & 7;
	if (size == 3) {
		if (mode == 1) return 10;                              // DBcc: table 10, outcome extras at run time
		return mode == 0 ? 4 : 8 + ea_time(mode, reg, false);  // Scc
	}
	if (mode == 1) return 8;                                   // ADDQ/SUBQ #,An: word and long 8
	if (mode == 0) return size == 2 ? 8 : 4;
	return (size == 2 ? 12 : 8) + ea_time(mode, reg, size == 2);
}

// Line 6: Bcc/BRA/BSR.
static int cyc_line6(uint16_t w) { return ((w >> 8) & 0xF) == 1 ? 18 : 10; }

// Lines 8 and C: OR / DIVU / DIVS / SBCD and AND / MULU / MULS / ABCD / EXG.
static int cyc_or_and(uint16_t w, bool is_and)
{
	const int op = (w >> 6) & 7, mode = (w >> 3) & 7, reg = w & 7;
	if (op == 3) return (is_and ? 38 : 140) + ea_time(mode, reg, false);   // MULU.W / DIVU.W
	if (op == 7) return (is_and ? 38 : 158) + ea_time(mode, reg, false);   // MULS.W / DIVS.W
	if (is_and) {
		if (op == 5 && mode <= 1) return 6;                    // EXG Dx,Dy / Ax,Ay
		if (op == 6 && mode == 1) return 6;                    // EXG Dx,Ay
	}
	const int size = op & 3;
	if (op < 4) return alu_ea_dn(mode, reg, size);
	if (op == 4 && mode <= 1) return mode == 0 ? 6 : 18;       // SBCD / ABCD
	if (mode <= 1) return 4;                                   // op 5/6 with register direct: rejected at run time
	return (size == 2 ? 12 : 8) + ea_time(mode, reg, size == 2);   // Dn op <ea> -> <ea>
}

// Lines 9 and D: SUB/SUBA/SUBX and ADD/ADDA/ADDX.
static int cyc_addsub(uint16_t w)
{
	const int op = (w >> 6) & 7, mode = (w >> 3) & 7, reg = w & 7;
	if (op == 3 || op == 7) return alu_ea_an(mode, reg, op == 7);
	const int size = op & 3;
	if (op < 4) return alu_ea_dn(mode, reg, size);
	if (mode <= 1) {                                           // ADDX / SUBX (M68000 UM Table 8-11)
		if (mode == 0) return size == 2 ? 8 : 4;
		return size == 2 ? 30 : 18;
	}
	return (size == 2 ? 12 : 8) + ea_time(mode, reg, size == 2);
}

// Line B: CMP / CMPA / CMPM / EOR.
static int cyc_cmpeor(uint16_t w)
{
	const int op = (w >> 6) & 7, mode = (w >> 3) & 7, reg = w & 7;
	if (op == 3 || op == 7) return 6 + ea_time(mode, reg, op == 7);   // CMPA
	const int size = op & 3;
	if (op < 4) return (size == 2 ? 6 : 4) + ea_time(mode, reg, size == 2);   // CMP
	if (mode == 1) return size == 2 ? 20 : 12;                 // CMPM
	if (mode == 0) return size == 2 ? 8 : 4;                   // EOR Dn,Dn
	return (size == 2 ? 12 : 8) + ea_time(mode, reg, size == 2);
}

// Line E: shifts and rotates. Register forms hold 6 (B/W) or 8 (L); the 2n is added at run time.
static int cyc_lineE(uint16_t w)
{
	const int size = (w >> 6) & 3;
	if (size == 3) return 8 + ea_time((w >> 3) & 7, w & 7, false);   // memory shift by 1 (M68000 UM Table 8-7)
	return size == 2 ? 8 : 6;
}

static void build_cycles()
{
	for (uint32_t i = 0; i < 65536; ++i) {
		const uint16_t op = (uint16_t)i;
		int c = 0;
		if (s_optable[i] != op_illegal) {
			switch (op >> 12) {
			case 0x0: c = cyc_line0(op); break;
			case 0x1: case 0x2: case 0x3: c = cyc_move(op); break;
			case 0x4: c = cyc_line4(op); break;
			case 0x5: c = cyc_line5(op); break;
			case 0x6: c = cyc_line6(op); break;
			case 0x7: c = 4; break;                            // MOVEQ (bit 8 set is rejected at run time: also 4)
			case 0x8: c = cyc_or_and(op, false); break;
			case 0x9: case 0xD: c = cyc_addsub(op); break;
			case 0xB: c = cyc_cmpeor(op); break;
			case 0xC: c = cyc_or_and(op, true); break;
			case 0xE: c = cyc_lineE(op); break;
			default: break;
			}
		}
		s_cycles[i] = (uint8_t)c;
	}
}

cpu_m68000::cpu_m68000(MemoryReadByte* r8, MemoryWriteByte* w8,
	MemoryReadWord* r16, MemoryWriteWord* w16, int cpu_num)
	: m_read8(r8), m_write8(w8), m_read16(r16), m_write16(w16), m_cpu_num(cpu_num) {
	static const bool s_table_built = (build_optable(), build_cycles(), true);   // once, thread-safe, before any exec()
	(void)s_table_built;
	std::memset(dar, 0, sizeof(dar));
	sp_other = pc = ppc = 0; ir = 0;
	flag_n = flag_z = flag_v = flag_c = flag_x = 0; int_mask = 7;
	s_flag = true; t_flag = trace_pending = stopped = halted = false;
	cycles_left = 0; odometer = 0; irq_pending = 0; m_tick_base = 0;
	reset();
	LOG_INFO("cpu_m68000[%d] init (from-scratch core): PC=%08X SP=%08X SR=%04X",
		m_cpu_num, pc, dar[15], make_sr());
}
cpu_m68000::~cpu_m68000() {}

// The MC68000 has a 24-bit address bus; mask all addresses before bus access.
uint32_t cpu_m68000::read8(uint32_t address) {
	address &= 0x00FFFFFF;
	for (MemoryReadByte* m = m_read8; m->lowAddr != 0xffffffff; ++m)
		if (address >= m->lowAddr && address <= m->highAddr)
			return m->memoryCall ? (uint8_t)m->memoryCall(address - m->lowAddr, m)
			: (uint8_t)AAE_READ_BYTE((uint8_t*)m->pUserArea, address - m->lowAddr);
	M68K_LOG("unhandled r8 %x", address); return 0;
}
void cpu_m68000::write8(uint32_t address, uint32_t value) {
	address &= 0x00FFFFFF;
	for (MemoryWriteByte* m = m_write8; m->lowAddr != 0xffffffff; ++m)
		if (address >= m->lowAddr && address <= m->highAddr) {
			if (m->memoryCall) m->memoryCall(address - m->lowAddr, (uint8_t)value, m);
			else AAE_WRITE_BYTE((uint8_t*)m->pUserArea, address - m->lowAddr, (uint8_t)value);
			return;
		}
}
// Word / long accesses at an odd address raise the address error before any bus cycle; the
// faulting address is recorded unmasked (the chip stacks all 32 bits of it). Outside Strict mode
// data_address_error() returns and the access goes ahead misaligned, as in the older core.
// The word handler walk is force-inlined into both read16 and read16_bus: a call from read16
// to read16_bus measurably slowed the hot path.
static M68K_FORCEINLINE uint32_t walk_read16(MemoryReadWord* m, uint32_t address) {
	address &= 0x00FFFFFF;
	for (; m->lowAddr != 0xffffffff; ++m)
		if (address >= m->lowAddr && address <= m->highAddr)
			return m->memoryCall ? (uint16_t)m->memoryCall(address - m->lowAddr, m)
			: (uint16_t)AAE_READ_WORD((uint8_t*)m->pUserArea, address - m->lowAddr);
	M68K_LOG("unhandled r16 %x", address); return 0;
}
uint32_t cpu_m68000::read16(uint32_t address) {
	if (address & 1) return read16_odd(address);
	return walk_read16(m_read16, address);
}
uint32_t cpu_m68000::read16_bus(uint32_t address) { return walk_read16(m_read16, address); }
static M68K_FORCEINLINE void walk_write16(MemoryWriteWord* m, uint32_t address, uint32_t value) {
	address &= 0x00FFFFFF;
	for (; m->lowAddr != 0xffffffff; ++m)
		if (address >= m->lowAddr && address <= m->highAddr) {
			if (m->memoryCall) m->memoryCall(address - m->lowAddr, (uint16_t)value, m);
			else AAE_WRITE_WORD((uint8_t*)m->pUserArea, address - m->lowAddr, (uint16_t)value);
			return;
		}
}
void cpu_m68000::write16(uint32_t address, uint32_t value) {
	if (address & 1) { write16_odd(address, value); return; }
	walk_write16(m_write16, address, value);
}
uint32_t cpu_m68000::read32(uint32_t a) {
	if (a & 1) return read32_odd(a);
	return (read16_bus(a) << 16) | read16_bus(a + 2);
}
void cpu_m68000::write32(uint32_t a, uint32_t v) {
	if (a & 1) { write32_odd(a, v); return; }
	write16(a, (v >> 16) & 0xffff); write16(a + 2, v & 0xffff);
}
// Odd word / long accesses, kept out of line so the accessors above stay lean. Strict: the address
// error is thrown. Off / Warn: data_address_error() returns (after the Warn log) and the access goes
// ahead misaligned, exactly as the older core did it (one warning per long access).
M68K_NOINLINE uint32_t cpu_m68000::read16_odd(uint32_t a) {
	data_address_error(a, false, false);
	return walk_read16(m_read16, a);
}
M68K_NOINLINE void cpu_m68000::write16_odd(uint32_t a, uint32_t v) {
	data_address_error(a, true, false);
	walk_write16(m_write16, a, v);
}
M68K_NOINLINE uint32_t cpu_m68000::read32_odd(uint32_t a) {
	data_address_error(a, false, true);
	return (read16_bus(a) << 16) | read16_bus(a + 2);
}
M68K_NOINLINE void cpu_m68000::write32_odd(uint32_t a, uint32_t v) {
	data_address_error(a, true, true);
	walk_write16(m_write16, a, (v >> 16) & 0xffff); walk_write16(m_write16, a + 2, v & 0xffff);
}
uint16_t cpu_m68000::make_sr() const {
	return (uint16_t)((t_flag << 15) | (s_flag << 13) | ((int_mask & 7) << 8)
		| (flag_x ? 0x10 : 0) | (flag_n ? 0x08 : 0) | (flag_z ? 0x04 : 0) | (flag_v ? 0x02 : 0) | (flag_c ? 0x01 : 0));
}
uint16_t cpu_m68000::GetSR() const { return make_sr(); }
void cpu_m68000::set_ccr(uint8_t c) {
	flag_x = (c >> 4) & 1; flag_n = (c >> 3) & 1; flag_z = (c >> 2) & 1; flag_v = (c >> 1) & 1; flag_c = c & 1;
}
void cpu_m68000::set_sr(uint16_t sr) {
	bool new_s = (sr >> 13) & 1;
	if (new_s != s_flag) {                 // swap active SP
		uint32_t tmp = dar[15]; dar[15] = sp_other; sp_other = tmp;
	}
	t_flag = (sr >> 15) & 1; s_flag = new_s; int_mask = (sr >> 8) & 7; set_ccr((uint8_t)(sr & 0x1F));
}
void cpu_m68000::reset() {
	s_flag = true; t_flag = trace_pending = false; int_mask = 7; stopped = halted = false;
	sp_other = 0;
	dar[15] = read32(0x000000);
	pc = read32(0x000004); ppc = pc;
	flag_n = flag_z = flag_v = flag_c = flag_x = 0;
	irq_pending = 0;
	if (pc & 1) {                          // the first prefetch faults during reset processing (double fault)
		if (address_errors_strict()) enter_halt("odd reset vector");
		else if (m_ae_mode == AddressErrorMode::Warn) note_misaligned(pc, false, false, true);
	}
}
// Halts the core (it stays halted until reset()): one Info line per halt event.
void cpu_m68000::enter_halt(const char* why) {
	(void)why;                             // unused when the logger is stubbed
	if (halted) return;
	halted = true;
	++m_halt_count;
	LOG_INFO("cpu_m68000[%d]: CPU halted: %s, PC=$%06X", m_cpu_num, why, pc & 0xFFFFFF);
}
// Pushes the group 1/2 frame (PC, then SR) on the supervisor stack and vectors; charges
// 'cycles', the exception's total time (M68000 UM Table 8-14). An odd SSP would fault on the
// chip's first frame write, and the address-error frame would then fault on the same odd
// stack: a double fault, so the CPU halts. An odd handler address faults on its first
// prefetch, after everything but the two prefetches.
void cpu_m68000::push_exception_frame(uint16_t sr, int vector, int cycles) {
	if ((dar[15] & 1) && address_errors_strict()) { enter_halt("exception frame pushed to an odd SSP (double fault)"); return; }
	const int start = cycles_left;                // raise_exc has given back the table time: the exception's clocks count from here
	dar[15] -= 4; write32(dar[15], pc);   // push PC
	dar[15] -= 2; write16(dar[15], sr);   // push SR
	pc = read32(vector * 4);
	if (pc & 1) fetch_address_error(pc, cycles - 8, pc, start);
	cycles_left -= cycles;
}
// Builds the exception frame and vectors; charges 'cycles', the exception's total
// time (M68000 UM Table 8-14).
void cpu_m68000::take_exception(int vector, int cycles) {
	uint16_t sr = make_sr();
	if (!s_flag) { uint32_t t = dar[15]; dar[15] = sp_other; sp_other = t; s_flag = true; }
	t_flag = false;
	push_exception_frame(sr, vector, cycles);
}
// Trace exception (vector 9) for the instruction that just completed with T set at its start:
// group 1/2 frame with the next instruction's PC and the SR as it stands (T still set if the
// instruction left it set), 34 clocks (M68000 UM Table 8-14). A trace after STOP resumes the CPU.
void cpu_m68000::take_trace() {
	if (m_trace_count++ == 0)
		LOG_INFO("cpu_m68000[%d]: first trace exception (T bit set), after the instruction at PC=$%06X", m_cpu_num, ppc & 0xFFFFFF);
	trace_pending = false;
	stopped = false;
	take_exception(9, 34);
}

// -----------------------------------------------------------------------------
// Address error (vector 3, group 0)
//
// The throwers record the access and throw address_fault; exec() catches it and calls
// address_error_exception(). Data faults are thrown from read16/read32/write16/write32
// deep inside a handler, so the frame details (stacked PC, clocks before the abort,
// what the aborted instruction leaves in its registers) are worked out afterwards from
// the opcode by resolve_data_fault(). Jumps and exception vectors know them up front.
// -----------------------------------------------------------------------------
// Inside an instruction, the clocks count from its start: cycles_left plus the table time
// exec() charged up front (no handler charges extra time before its memory accesses).
void cpu_m68000::data_address_error(uint32_t addr, bool write, bool is_long) {
	if (m_ae_mode != AddressErrorMode::Strict) {
		if (m_ae_mode == AddressErrorMode::Warn) note_misaligned(addr, write, is_long, false);
		return;
	}
	m_ae_start = cycles_left + s_cycles[ir];
	m_ae_addr = addr; m_ae_write = write; m_ae_long = is_long; m_ae_program = false; m_ae_resolved = false;
	throw address_fault{};
}
void cpu_m68000::fetch_address_error(uint32_t target, int pre, uint32_t stacked_pc, int start) {
	if (m_ae_mode != AddressErrorMode::Strict) {
		if (m_ae_mode == AddressErrorMode::Warn) note_misaligned(target, false, false, true);
		return;
	}
	m_ae_start = (start == INT_MIN) ? cycles_left + s_cycles[ir] : start;
	m_ae_addr = target; m_ae_write = false; m_ae_long = false; m_ae_program = true; m_ae_resolved = true;
	m_ae_pre = pre; m_ae_spc = stacked_pc;
	throw address_fault{};
}

// Warn mode: an odd access that goes ahead misaligned. The first one of this core at Info,
// later ones counted and at Debug.
void cpu_m68000::note_misaligned(uint32_t addr, bool write, bool is_long, bool fetch) {
	++m_ae_count;
	if (m_ae_count == 1)
		LOG_INFO("cpu_m68000[%d]: misaligned %s %s %s at $%06X, PC=$%06X IR=$%04X (address error not raised: m68000_address_errors = warn)",
			m_cpu_num, write ? "write" : "read", is_long ? "long" : "word", fetch ? "instruction fetch" : "data",
			addr & 0xFFFFFF, ppc & 0xFFFFFF, ir);
	else
		LOG_DEBUG("cpu_m68000[%d]: misaligned access #%u: %s %s %s at $%06X, PC=$%06X IR=$%04X", m_cpu_num, m_ae_count,
			write ? "write" : "read", is_long ? "long" : "word", fetch ? "instruction fetch" : "data",
			addr & 0xFFFFFF, ppc & 0xFFFFFF, ir);
}

// Group-0 frame, 7 words, written in the chip's order (SingleStepTests bus logs): PC low,
// SR, PC high, IR, access address low, status word, access address high. Status word:
// IR bits 15-5, bit 4 R/W (1 = read), bit 3 I/N (always 0 in the suite data), bits 2-0 the
// function code (1 user data, 2 user program, 5 supervisor data, 6 supervisor program).
// Total time: the clocks the instruction ran before the faulting bus cycle + 58 (the aborted
// cycle 4, 8 idle, 7 frame writes 28, vector 8, 2 idle, 2 prefetches 8).
void cpu_m68000::address_error_exception() {
	int pre = m_ae_pre;
	uint32_t spc = m_ae_spc;
	uint16_t sir = ir;
	bool program = m_ae_program;
	if (!m_ae_resolved) resolve_data_fault(pre, spc, sir, program);
	// Diagnostics: the first address error of this core at Info, later ones at Debug (a fault loop
	// must not flood the Info log).
	++m_ae_count;
	if (m_ae_count == 1)
		LOG_INFO("cpu_m68000[%d]: address error: %s %s %s at $%06X, PC=$%06X IR=$%04X (vector 3)", m_cpu_num,
			m_ae_write ? "write" : "read", m_ae_long ? "long" : "word", m_ae_program ? "instruction fetch" : "data",
			m_ae_addr & 0xFFFFFF, ppc & 0xFFFFFF, ir);
	else
		LOG_DEBUG("cpu_m68000[%d]: address error #%u: %s %s %s at $%06X, PC=$%06X IR=$%04X", m_cpu_num, m_ae_count,
			m_ae_write ? "write" : "read", m_ae_long ? "long" : "word", m_ae_program ? "instruction fetch" : "data",
			m_ae_addr & 0xFFFFFF, ppc & 0xFFFFFF, ir);

	// Function code: S as it was for the faulting access (nothing changes it between the throw and here).
	const uint16_t ssw = (uint16_t)((sir & 0xFFE0) | (m_ae_write ? 0 : 0x10) | (s_flag ? 4 : 0) | (program ? 2 : 1));

	trace_pending = false;                 // the aborted instruction never completes, so it is not traced
	stopped = false;
	cycles_left = m_ae_start - (pre + 58);
	const uint16_t sr = make_sr();
	if (!s_flag) { uint32_t t = dar[15]; dar[15] = sp_other; sp_other = t; s_flag = true; }
	t_flag = false;
	const uint32_t sp = dar[15];
	if (sp & 1) { enter_halt("address error frame pushed to an odd SSP (double fault)"); return; }
	write16(sp - 2, spc & 0xFFFF);
	write16(sp - 6, sr);
	write16(sp - 4, spc >> 16);
	write16(sp - 8, sir);
	write16(sp - 10, m_ae_addr & 0xFFFF);
	write16(sp - 14, ssw);
	write16(sp - 12, m_ae_addr >> 16);
	dar[15] = sp - 14;
	pc = read32(3 * 4);
	if (pc & 1) enter_halt("odd address error vector (double fault)");
}

// Clocks before the first operand access of an effective address, and how far past the
// opcode the stacked PC has moved over that EA's extension words (SingleStepTests data:
// absolute addresses count, d16/d8 displacements do not; -(An) adds 2 for byte/word).
static void ae_ea_timing(int mode, int reg, int size, int& pre, int& dpc)
{
	pre = 0; dpc = 0;
	switch (mode) {
	case 4: pre = 2; dpc = (size == 2) ? 0 : 2; break;         // -(An): 2 idle clocks
	case 5: pre = 4; break;                                     // d16(An): extension fetch
	case 6: pre = 6; break;                                     // d8(An,Xn): fetch + 2 idle
	case 7:
		switch (reg) {
		case 0: pre = 4; dpc = 2; break;                        // abs.W
		case 1: pre = 8; dpc = 4; break;                        // abs.L
		case 2: pre = 4; break;                                 // d16(PC)
		case 3: pre = 6; break;                                 // d8(PC,Xn)
		}
		break;
	}
}
// Extension bytes an EA occupies in the instruction stream.
static int ea_ext_bytes(int mode, int reg, int size)
{
	if (mode == 5 || mode == 6) return 2;
	if (mode == 7) {
		if (reg == 1) return 4;
		if (reg == 4) return size == 2 ? 4 : 2;
		return 2;
	}
	return 0;
}

// Works out the frame for a data access that faulted inside the instruction in 'ir':
// the clocks before the abort ('pre'), the stacked PC, the stacked IR and the address space,
// and leaves the registers the way the chip's aborted instruction leaves them. The rules
// are from the SingleStepTests m68000 data (MAME's microcoded 68000); forms the suite never
// faults (stack pushes/pops at an odd SP) use the same pattern and are noted as such.
void cpu_m68000::resolve_data_fault(int& pre, uint32_t& spc, uint16_t& sir, bool& program)
{
	const uint16_t w = ir;
	const int line = w >> 12, opm = (w >> 6) & 7, mode = (w >> 3) & 7, reg = w & 7;
	int size = 1;                                // size of the faulting EA operand (1 word, 2 long)
	int before = 0, before_bytes = 0;            // immediate operand fetched ahead of that EA
	program = false; sir = w;

	switch (line) {
	case 0x0:                                    // ORI/ANDI/SUBI/ADDI/EORI/CMPI #,<ea> (bit ops and MOVEP are byte accesses)
		size = ((w >> 6) & 3) == 2 ? 2 : 1;
		before = size == 2 ? 8 : 4; before_bytes = size == 2 ? 4 : 2;
		break;
	case 0x1: case 0x2: case 0x3: {              // MOVE / MOVEA
		size = (line == 2) ? 2 : 1;
		if (!m_ae_write) break;                  // source read: the generic rule
		// Destination write: the source operand has been read; set the flags the frame stacks.
		const int dmode = opm, dreg = (w >> 9) & 7;
		move_fault_flags(this, ae_move_value, size, mode, reg, dmode, dreg);
		const bool reg_src = mode <= 1 || (mode == 7 && reg == 4);
		int dst_pre;
		switch (dmode) {
		case 5: case 4: dst_pre = 4; break;      // -(An): the prefetch comes before the write; d16(An): extension fetch
		case 6: dst_pre = 6; break;
		case 7: dst_pre = (dreg == 1 && reg_src) ? 8 : 4; break;
		default: dst_pre = 0; break;             // (An), (An)+
		}
		pre = (mode <= 1 ? 0 : ea_time(mode, reg, size == 2)) + dst_pre;
		spc = ppc + 4 + ea_ext_bytes(mode, reg, size) + ((dmode == 7 && dreg == 1 && reg_src) ? 2 : 0);
		if (dmode == 3) dar[8 + dreg] -= (size == 2) ? 4 : 2;    // (An)+ destination: not incremented yet
		if (dmode == 4 && size == 2) { dar[8 + dreg] += 4; m_ae_addr += 2; }   // -(An) long: the low word at An-2 is written first, An not yet decremented
		if (dmode == 4 && size == 1) sir = (uint16_t)read16_bus(pc);   // MOVE.W -(An): the prefetch has already moved the next opcode into IR
		return;
	}
	case 0x4:
		if ((w & 0xFB80) == 0x4880) {            // MOVEM: faults on the first transfer, after the mask fetch
			int p, d; ae_ea_timing(mode, reg, 2, p, d);
			if (mode == 4) p = 0;
			pre = 4 + p;
			spc = ppc + 6 + ((mode >= 5) ? ea_ext_bytes(mode, reg, 1) : 0);
			program = (mode == 7 && (reg == 2 || reg == 3));
			if (mode == 4 && (w & 0x0040)) m_ae_addr += 2;   // MOVEM.L to -(An) writes each register's low word first
			return;                              // An is only written back when MOVEM completes
		}
		if ((w & 0xFFF8) == 0x4E58) {            // UNLK: the read at An (the new SP) faults; SP not yet loaded
			pre = 0; spc = ppc + 4;
			return;
		}
		if (w == 0x4E75 || w == 0x4E77 || w == 0x4E73) {   // RTS / RTR / RTE at an odd SP (not in the suite)
			pre = 0; spc = ppc + 4;
			return;
		}
		if ((w & 0xFFF8) == 0x4E50 || (w & 0xFFC0) == 0x4840 || (w & 0xFFC0) == 0x4E80) {   // LINK / PEA / JSR push at an odd SP (not in the suite)
			// A long push follows the suite's MOVE.L -(An) rule: the low word at SP-2 is written first,
			// SP not yet decremented.
			pre = 4; spc = ppc + 4;
			dar[15] += 4; m_ae_addr += 2;
			return;
		}
		size = ((w & 0xFFC0) == 0x40C0 || (w & 0xFFC0) == 0x44C0 || (w & 0xFFC0) == 0x46C0 || (w & 0xF1C0) == 0x4180)
			? 1 : (((w >> 6) & 3) == 2 ? 2 : 1);   // MOVE from/to SR/CCR, CHK: word; NEGX/CLR/NEG/NOT/TST: by size
		break;
	case 0x5:                                    // ADDQ/SUBQ #,<ea>
		size = ((w >> 6) & 3) == 2 ? 2 : 1;
		break;
	case 0x6:                                    // BSR push at an odd SP (not in the suite): as LINK / PEA / JSR above
		pre = 2; spc = ppc + 2;
		dar[15] += 4; m_ae_addr += 2;
		return;
	case 0x8: case 0xC:                          // OR/AND, DIVU/DIVS/MULU/MULS
		size = (opm == 3 || opm == 7) ? 1 : ((opm & 3) == 2 ? 2 : 1);
		break;
	case 0x9: case 0xD: case 0xB:
		if (opm == 3 || opm == 7) { size = (opm == 7) ? 2 : 1; break; }   // ADDA/SUBA/CMPA
		size = (opm & 3) == 2 ? 2 : 1;
		if (opm >= 4 && mode == 1) {             // CMPM / ADDX / SUBX memory forms (two operands)
			const int rx = (w >> 9) & 7, inc = (size == 2) ? 4 : 2;
			spc = ppc + 4;
			if (line == 0xB) {                   // CMPM (Ay)+,(Ax)+: the source read faults first if it is odd
				const bool src_fault = (m_ae_addr + inc == dar[8 + reg]);
				pre = src_fault ? 0 : (size == 2 ? 8 : 4);
				if (!src_fault) dar[8 + rx] -= inc;          // destination: Ax not incremented
				else if (size == 2) dar[8 + reg] -= 2;       // source long: Ay has advanced by 2 only (word: by 2, as done)
				return;
			}
			// ADDX/SUBX -(Ay),-(Ax): the source read faults first if it is odd
			const bool src_fault = (m_ae_addr == dar[8 + reg]);
			const int r = src_fault ? reg : rx;
			pre = src_fault ? 2 : (size == 2 ? 10 : 6);
			if (size == 2) { dar[8 + r] += 4; m_ae_addr += 2; }   // long: the low word at An-2 is read first, An not yet decremented
			return;
		}
		break;
	case 0xE:                                    // memory shift / rotate (word)
		size = 1;
		break;
	default:
		pre = 0; spc = ppc + 2;
		return;
	}

	int p, d;
	ae_ea_timing(mode, reg, size, p, d);
	pre = before + p;
	spc = ppc + 2 + before_bytes + d;
	if (mode == 3 && size == 2) dar[8 + reg] -= 4;   // (An)+ long: not incremented yet (word: incremented by 2, as done)
	program = (mode == 7 && (reg == 2 || reg == 3));   // PC-relative operands are read in program space
}
// Pending events at an instruction boundary (the slow path of the loop): the trace exception
// for the instruction that just ran, a pending interrupt, STOP / halt, and whether the coming
// instruction is traced. Trace comes before a pending interrupt: the trace frame is stacked
// first and the interrupt is then taken on top of it, as on the chip. Returns 0 to run the next
// instruction, 1 when the budget ran out, 2 when the CPU is stopped or halted (idle slice).
int cpu_m68000::service_events() {
	if (halted) return 2;                          // a halted CPU runs nothing and ignores interrupts until reset()
	if (trace_pending) { take_trace(); if (halted) return 2; if (cycles_left <= 0) return 1; }
	if (irq_pending) { check_interrupts(); if (halted) return 2; if (cycles_left <= 0) return 1; }
	if (stopped) return 2;
	trace_pending = t_flag;                        // T at the start of the coming instruction decides its trace
	return 0;
}
int cpu_m68000::exec(int cycles) {
	cycles_left = cycles;
	m_slice_cycles = cycles;            // baseline for cycles_run_this_slice()
	m_yield_requested = false;          // drop any stale request from outside exec()
	bool idle = false;
	// The try costs nothing while nothing is thrown (table-based exception handling); an odd
	// word/long access throws address_fault out of the instruction, which is aborted.
	for (;;) {
		try {
			do {
				// One test keeps the common path to a single branch; the rest is in service_events().
				if (irq_pending | (uint8_t)trace_pending | (uint8_t)t_flag | (uint8_t)stopped | (uint8_t)halted) {
					const int e = service_events();
					if (e) { idle = (e == 2); break; }
				}
				ppc = pc;
				ir = (uint16_t)fetch16();
				cycles_left -= s_cycles[ir];        // documented static time; handlers add only the extras
				s_optable[ir](this);
				if (m_yield_requested) break;   // cooperative yield: stop after this instruction
			} while (cycles_left > 0);
			break;
		}
		catch (const address_fault&) {
			address_error_exception();
			if (m_yield_requested || cycles_left <= 0) break;
		}
	}
	if (idle || halted) {                   // stopped at a boundary, or halted anywhere in the slice
		odometer += cycles;                 // the whole slice counts, including what ran before STOP / the halt
		cycles_left = 0; m_slice_cycles = 0; timer_update(cycles, m_cpu_num); return cycles;
	}
	int ran = cycles - cycles_left;
	odometer += ran;
	// Collapse the intra-slice delta to 0 *before* timer_update so any timer
	// callback it fires (e.g. the PIT OUT pin -> IRQ) sees a clock that already
	// absorbed this slice rather than counting 'ran' a second time.
	m_slice_cycles = cycles_left;
	// Drive the AAE timer subsystem from inside the core (like cpu_z80 / cpu_6502 / cpu_m6809). 
	timer_update(ran, m_cpu_num);
	return ran;
}
int cpu_m68000::get_ticks(int reset) {
	int t = (int)odometer - m_tick_base;
	if (reset) m_tick_base = (int)odometer;
	return t;
}
void cpu_m68000::end_timeslice() { request_yield(); }
void cpu_m68000::note_reset_instr() {
	if (!m_reset_logged) {
		m_reset_logged = true;
		LOG_INFO("cpu_m68000[%d]: RESET instruction executed at PC=%06X%s", m_cpu_num, ppc,
			m_reset_instr_cb ? "" : " (no driver hook)");
	}
	if (m_reset_instr_cb) m_reset_instr_cb(m_cpu_num);
}
// irq_pending is a BITMASK of pending interrupt levels (bit n = level n asserted),
// NOT a single latched level. The 68000's IPL pins reflect the HIGHEST pending
// device; lower-priority requests stay pending while a higher one is serviced.
// A single-level latch (last-writer-wins) silently dropped a pending IRQ when two
// sources (e.g. cchasm's timer IRQ4 + refresh IRQ2) asserted in the same window.
void cpu_m68000::irq_line(int level) {
	if (level <= 0) { irq_pending = 0; return; }   // level 0 / negative = clear all pending
	if (level > 7) level = 7;
	irq_pending |= (uint8_t)(1u << level);
}
void cpu_m68000::check_interrupts() {
	if (irq_pending == 0) return;
	int level = 7;                                 // find the highest pending level
	while (level > 0 && !(irq_pending & (1u << level))) --level;
	if (level == 0) return;
	if (level == 7 || level > int_mask) {
		int vec;
		if (m_int_ack_cb) {
			int r = m_int_ack_cb(level);
			vec = (r == CPU_M68000_INT_ACK_AUTOVECTOR) ? (0x18 + level) : (r & 0xff);
		}
		else vec = 0x18 + level;
		stopped = false;
		irq_pending &= ~(uint8_t)(1u << level);    // clear ONLY the serviced level; others stay pending
		uint16_t sr = make_sr();
		if (!s_flag) { uint32_t t = dar[15]; dar[15] = sp_other; sp_other = t; s_flag = true; }
		t_flag = false;
		int_mask = level;
		push_exception_frame(sr, vec, 44);
		//M68K_LOG("M68K IRQ svc L%d  ppc=%06X dst=%06X", level, (unsigned)ppc, (unsigned)pc);  // DEBUG (vertigo)
	}
}
static inline uint32_t sext8(uint32_t v) { return (uint32_t)(int32_t)(int8_t)v; }
static inline uint32_t sext16(uint32_t v) { return (uint32_t)(int32_t)(int16_t)v; }

uint32_t cpu_m68000::ea_addr(int mode, int reg, int size) {
	switch (mode) {
	case 2: return dar[8 + reg];                                   // (An)
	case 3: {
		uint32_t a = dar[8 + reg]; int inc = (size == 2 ? 4 : size == 1 ? 2 : (reg == 7 ? 2 : 1));
		dar[8 + reg] += inc; return a;
	}                        // (An)+
	case 4: {
		int dec = (size == 2 ? 4 : size == 1 ? 2 : (reg == 7 ? 2 : 1));
		dar[8 + reg] -= dec; return dar[8 + reg];
	}               // -(An)
	case 5: { uint32_t d = sext16(fetch16()); return dar[8 + reg] + d; }// d16(An)
	case 6: {
		uint16_t ext = (uint16_t)fetch16();
		int xreg = (ext >> 12) & 0xF; uint32_t xv = dar[xreg];
		if (!(ext & 0x0800)) xv = sext16(xv);
		return dar[8 + reg] + sext8(ext) + xv;
	}                  // d8(An,Xn)
	case 7:
		switch (reg) {
		case 0: return sext16(fetch16());                         // abs.W
		case 1: return fetch32();                                 // abs.L
		case 2: { uint32_t base = pc; uint32_t d = sext16(fetch16()); return base + d; } // d16(PC)
		case 3: {
			uint32_t base = pc; uint16_t ext = (uint16_t)fetch16();
			int xreg = (ext >> 12) & 0xF; uint32_t xv = dar[xreg];
			if (!(ext & 0x0800)) xv = sext16(xv);
			return base + sext8(ext) + xv;
		}                    // d8(PC,Xn)
		}
	}
	return 0; // Dn/An/imm have no address
}
uint32_t cpu_m68000::ea_read(int mode, int reg, int size) {
	if (mode == 0) { uint32_t v = dar[reg]; return size == 0 ? (v & 0xff) : size == 1 ? (v & 0xffff) : v; }
	if (mode == 1) { uint32_t v = dar[8 + reg]; return size == 1 ? sext16(v) : v; }
	if (mode == 7 && reg == 4) { // immediate
		if (size == 0) return fetch16() & 0xff;
		if (size == 1) return fetch16() & 0xffff;
		return fetch32();
	}
	uint32_t a = ea_addr(mode, reg, size);
	return ea_read_addr(mode, reg, size, a);
}
uint32_t cpu_m68000::ea_read_addr(int, int, int size, uint32_t a) {
	return size == 0 ? read8(a) : size == 1 ? read16(a) : read32(a);
}
void cpu_m68000::ea_write(int mode, int reg, int size, uint32_t v) {
	if (mode == 0) {
		if (size == 0) dar[reg] = (dar[reg] & ~0xffu) | (v & 0xff);
		else if (size == 1) dar[reg] = (dar[reg] & ~0xffffu) | (v & 0xffff);
		else dar[reg] = v;
		return;
	}
	if (mode == 1) { dar[8 + reg] = size == 1 ? sext16(v) : v; return; }
	uint32_t a = ea_addr(mode, reg, size);
	if (size == 0) write8(a, v); else if (size == 1) write16(a, v); else write32(a, v);
}
static inline void setNZ(cpu_m68000* c, uint32_t v, int size) {
	uint32_t m = size == 0 ? 0x80 : size == 1 ? 0x8000 : 0x80000000;
	uint32_t mask = size == 0 ? 0xff : size == 1 ? 0xffff : 0xffffffff;
	c->flag_n = (v & m) ? 1 : 0; c->flag_z = (v & mask) ? 0 : 1; c->flag_v = 0; c->flag_c = 0;
}
// MOVE whose destination write takes an address error: the condition codes the frame stacks
// depend on how far the chip's flag evaluation got before the write (SingleStepTests data).
// Word: N/Z/V/C already set. Long: the chip evaluates the low word, then the high word, and
// the destination mode decides where the first write falls in that sequence.
static void move_fault_flags(cpu_m68000* c, uint32_t v, int size, int smode, int sreg, int dmode, int dreg)
{
	if (size != 2) { setNZ(c, v, size); return; }
	const bool reg_src = smode <= 1 || (smode == 7 && sreg == 4);   // Dn, An or #imm: no source bus cycles
	if (reg_src) {
		if (dmode == 2 || dmode == 3) return;                          // (An), (An)+: the write comes first, flags untouched
		if (dmode == 5 || dmode == 6) {                                // d16(An), d8(An,Xn): N and Z from the high word, V and C kept
			c->flag_n = (v >> 31) & 1; c->flag_z = (v >> 16) ? 0 : 1;
			return;
		}
		setNZ(c, v, 2);                                                // -(An), absolute: all set
		return;
	}
	if (dmode == 2 || dmode == 3 || (dmode == 7 && dreg == 1)) setNZ(c, v & 0xFFFF, 1);   // only the low word evaluated
	else setNZ(c, v, 2);
}
static void op_move(cpu_m68000* c) {
	uint16_t w = c->ir; int ssz = (w >> 12) & 3; int size = ssz == 1 ? 0 : ssz == 3 ? 1 : 2; // 01B 11W 10L
	int smode = (w >> 3) & 7, sreg = w & 7;
	int dmode = (w >> 6) & 7, dreg = (w >> 9) & 7;
	uint32_t v = c->ea_read(smode, sreg, size);
	// An address error on the write keeps the value for move_fault_flags (a try costs nothing here when
	// nothing is thrown; a plain store on every MOVE measurably did).
	try { c->ea_write(dmode, dreg, size, v); }
	catch (const cpu_m68000::address_fault&) { c->ae_move_value = v; throw; }
	setNZ(c, v, size);
}
static void op_movea(cpu_m68000* c) {
	uint16_t w = c->ir; int ssz = (w >> 12) & 3; int size = ssz == 3 ? 1 : 2; // word or long
	int smode = (w >> 3) & 7, sreg = w & 7; int dreg = (w >> 9) & 7;
	uint32_t v = c->ea_read(smode, sreg, size);
	c->dar[8 + dreg] = size == 1 ? sext16(v) : v;       // word source sign-extends to 32
}
static inline uint32_t szmask(int s) { return s == 0 ? 0xff : s == 1 ? 0xffff : 0xffffffff; }
static inline uint32_t szbit(int s) { return s == 0 ? 0x80 : s == 1 ? 0x8000 : 0x80000000; }

static uint32_t do_add(cpu_m68000* c, uint32_t a, uint32_t b, int s) {
	uint32_t m = szmask(s), sb = szbit(s);
	uint64_t full = (uint64_t)(a & m) + (uint64_t)(b & m);
	uint32_t r = (uint32_t)(full & m);
	c->flag_c = (full > (uint64_t)m) ? 1 : 0;
	c->flag_v = (((a ^ r) & (b ^ r)) & sb) ? 1 : 0;
	c->flag_x = c->flag_c; c->flag_n = (r & sb) ? 1 : 0; c->flag_z = r ? 0 : 1;
	return r;
}
static uint32_t do_sub(cpu_m68000* c, uint32_t a, uint32_t b, int s) { // a - b
	uint32_t m = szmask(s), r = (a - b) & m, sb = szbit(s);
	c->flag_c = (a & m) < (b & m);
	c->flag_v = (((a ^ b) & (a ^ r)) & sb) ? 1 : 0;
	c->flag_x = c->flag_c; c->flag_n = (r & sb) ? 1 : 0; c->flag_z = r ? 0 : 1;
	return r;
}
// Extended add/sub: include X, and Z is only ever CLEARED (multi-precision chains).
static uint32_t do_addx(cpu_m68000* c, uint32_t a, uint32_t b, int s) {
	uint32_t m = szmask(s), sb = szbit(s);
	uint64_t full = (uint64_t)(a & m) + (uint64_t)(b & m) + (uint64_t)(c->flag_x ? 1 : 0);
	uint32_t r = (uint32_t)(full & m);
	c->flag_c = (full > (uint64_t)m) ? 1 : 0;
	c->flag_v = (((a ^ r) & (b ^ r)) & sb) ? 1 : 0;
	c->flag_x = c->flag_c; c->flag_n = (r & sb) ? 1 : 0;
	if (r & m) c->flag_z = 0;
	return r;
}
static uint32_t do_subx(cpu_m68000* c, uint32_t a, uint32_t b, int s) { // a - b - X
	uint32_t m = szmask(s), sb = szbit(s);
	uint64_t full = (uint64_t)(a & m) - (uint64_t)(b & m) - (uint64_t)(c->flag_x ? 1 : 0);
	uint32_t r = (uint32_t)(full & m);
	c->flag_c = ((full >> 63) & 1) ? 1 : 0;   // borrow -> 64-bit underflow sets the top bit
	c->flag_v = (((a ^ b) & (a ^ r)) & sb) ? 1 : 0;
	c->flag_x = c->flag_c; c->flag_n = (r & sb) ? 1 : 0;
	if (r & m) c->flag_z = 0;
	return r;
}
// ADDX/SUBX shared driver: bit3 of the opcode picks Dy,Dx (0) or -(Ay),-(Ax) (1).
static void do_xop(cpu_m68000* c, int size, int rx, int ry, bool predec,
	uint32_t(*xop)(cpu_m68000*, uint32_t, uint32_t, int)) {
	if (!predec) { // Dy,Dx -> Dx
		uint32_t r = xop(c, c->dar[rx] & szmask(size), c->dar[ry] & szmask(size), size);
		c->dar[rx] = (c->dar[rx] & ~szmask(size)) | (r & szmask(size));
	}
	else {     // -(Ay),-(Ax) -> (Ax)
		int dy = size == 2 ? 4 : size == 1 ? 2 : (ry == 7 ? 2 : 1);
		c->dar[8 + ry] -= dy; uint32_t sv = (size == 0 ? c->read8(c->dar[8 + ry]) : size == 1 ? c->read16(c->dar[8 + ry]) : c->read32(c->dar[8 + ry]));
		int dx = size == 2 ? 4 : size == 1 ? 2 : (rx == 7 ? 2 : 1);
		c->dar[8 + rx] -= dx; uint32_t dv = (size == 0 ? c->read8(c->dar[8 + rx]) : size == 1 ? c->read16(c->dar[8 + rx]) : c->read32(c->dar[8 + rx]));
		uint32_t r = xop(c, dv, sv, size);
		if (size == 0)c->write8(c->dar[8 + rx], r); else if (size == 1)c->write16(c->dar[8 + rx], r); else c->write32(c->dar[8 + rx], r);
	}
}
static void do_cmp(cpu_m68000* c, uint32_t a, uint32_t b, int s) { // a - b, sets NZVC (X untouched)
	uint32_t m = szmask(s), r = (a - b) & m, sb = szbit(s);
	c->flag_c = (a & m) < (b & m);
	c->flag_v = (((a ^ b) & (a ^ r)) & sb) ? 1 : 0;
	c->flag_n = (r & sb) ? 1 : 0; c->flag_z = r ? 0 : 1;
}
// Shift/rotate a `size` value by `cnt`. type: 0=AS, 1=LS, 2=ROX, 3=RO. dir: 0=right, 1=left.
static uint32_t do_shift(cpu_m68000* c, uint32_t v, int cnt, int size, int type, int dir) {
	uint32_t m = szmask(size), sb = szbit(size); v &= m; bool carry = false;
	if (type == 3) {                               // RO (rotate, no X)
		if (cnt == 0) { c->flag_c = 0; }
		else if (dir) { for (int i = 0; i < cnt; i++) { carry = (v & sb) != 0; v = ((v << 1) | (carry ? 1 : 0)) & m; } c->flag_c = carry ? 1 : 0; }
		else { for (int i = 0; i < cnt; i++) { carry = (v & 1) != 0;  v = ((v >> 1) | (carry ? sb : 0)) & m; } c->flag_c = carry ? 1 : 0; }
		c->flag_v = 0;
	}
	else if (type == 2) {                        // ROX (rotate through X)
		if (cnt == 0) { c->flag_c = c->flag_x; }
		else {
			int x = c->flag_x ? 1 : 0;
			if (dir) { for (int i = 0; i < cnt; i++) { int nb = (v & sb) ? 1 : 0; v = ((v << 1) | x) & m; x = nb; } }
			else { for (int i = 0; i < cnt; i++) { int nb = (v & 1) ? 1 : 0;  v = ((v >> 1) | (x ? sb : 0)) & m; x = nb; } }
			c->flag_x = x; c->flag_c = x;
		}
		c->flag_v = 0;
	}
	else {                                   // AS / LS
		if (cnt == 0) { c->flag_c = 0; c->flag_v = 0; }
		else if (dir) {                          // left (ASL/LSL)
			bool ovf = false;
			for (int i = 0; i < cnt; i++) { bool om = (v & sb) != 0; carry = om; v = (v << 1) & m; if (type == 0 && om != ((v & sb) != 0)) ovf = true; }
			c->flag_c = carry ? 1 : 0; c->flag_x = carry ? 1 : 0; c->flag_v = (type == 0 && ovf) ? 1 : 0;
		}
		else {                               // right (ASR/LSR)
			int bits = (size == 0 ? 8 : size == 1 ? 16 : 32);
			bool msb = (v & sb) != 0;
			for (int i = 0; i < cnt; i++) { carry = (v & 1) != 0; v >>= 1; if (type == 0 && msb) v |= sb; v &= m; }
			if (type == 1 && cnt > bits) carry = false;   // LSR shifted past operand width: C=0. ASR keeps the sign bit as C/X (fx68k / chip microcode: OP_ASR sets C and X from the bit shifted out each step)
			c->flag_c = carry ? 1 : 0; c->flag_x = carry ? 1 : 0; c->flag_v = 0;
		}
	}
	c->flag_n = (v & sb) ? 1 : 0; c->flag_z = (v & m) ? 0 : 1;
	return v & m;
}
// Generic unary op over an EA operand. Computes the EA address ONCE (avoids the
// double-advance EA caveat). `compute` sets flags and returns the result; if
// write_back, the result is stored back to the same operand.
static void do_unary(cpu_m68000* c, int size, bool write_back,
	uint32_t(*compute)(cpu_m68000*, uint32_t, int)) {
	uint16_t w = c->ir; int mode = (w >> 3) & 7, reg = w & 7;
	uint32_t v, a = 0;
	if (mode == 0) v = c->dar[reg] & szmask(size);
	else { a = c->ea_addr(mode, reg, size); v = c->ea_read_addr(mode, reg, size, a); }
	uint32_t r = compute(c, v, size);
	if (write_back) {
		if (mode == 0) c->dar[reg] = (c->dar[reg] & ~szmask(size)) | (r & szmask(size));
		else { if (size == 0) c->write8(a, r); else if (size == 1) c->write16(a, r); else c->write32(a, r); }
	}
}
static uint32_t comp_neg(cpu_m68000* c, uint32_t v, int s) { return do_sub(c, 0, v, s); }
static uint32_t comp_not(cpu_m68000* c, uint32_t v, int s) { uint32_t m = szmask(s), sb = szbit(s), r = (~v) & m; c->flag_n = (r & sb) ? 1 : 0; c->flag_z = r ? 0 : 1; c->flag_v = 0; c->flag_c = 0; return r; }
static uint32_t comp_clr(cpu_m68000* c, uint32_t v, int s) { (void)v; (void)s; c->flag_n = 0; c->flag_z = 1; c->flag_v = 0; c->flag_c = 0; return 0; }
static uint32_t comp_tst(cpu_m68000* c, uint32_t v, int s) { uint32_t m = szmask(s), sb = szbit(s); c->flag_n = (v & sb) ? 1 : 0; c->flag_z = (v & m) ? 0 : 1; c->flag_v = 0; c->flag_c = 0; return v; }
static void op_neg(cpu_m68000* c) { int s = (c->ir >> 6) & 3; do_unary(c, s, true, comp_neg); }
static void op_not(cpu_m68000* c) { int s = (c->ir >> 6) & 3; do_unary(c, s, true, comp_not); }
static void op_clr(cpu_m68000* c) { int s = (c->ir >> 6) & 3; do_unary(c, s, true, comp_clr); }
static void op_tst(cpu_m68000* c) { int s = (c->ir >> 6) & 3; do_unary(c, s, false, comp_tst); }

static void op_lea(cpu_m68000* c) {
	uint16_t w = c->ir; int an = (w >> 9) & 7; int mode = (w >> 3) & 7, reg = w & 7;
	c->dar[8 + an] = c->ea_addr(mode, reg, 2);
}
// 0xD block: ADD (<ea>+Dn->Dn / Dn+<ea>-><ea>), ADDA (opmode 3/7), ADDX (opmode 4/5/6, ea-mode<=1)
static void op_add(cpu_m68000* c) {
	uint16_t w = c->ir; int rn = (w >> 9) & 7; int op = (w >> 6) & 7; int mode = (w >> 3) & 7, reg = w & 7;
	if (op == 3 || op == 7) {                                  // ADDA.W / ADDA.L (no flags)
		int size = (op == 3) ? 1 : 2;
		uint32_t v = c->ea_read(mode, reg, size); if (size == 1) v = sext16(v);
		c->dar[8 + rn] += v;
		return;
	}
	int size = op & 3;
	if (op < 4) {                                            // <ea> + Dn -> Dn
		uint32_t v = c->ea_read(mode, reg, size);
		uint32_t r = do_add(c, c->dar[rn], v, size);
		c->dar[rn] = (c->dar[rn] & ~szmask(size)) | (r & szmask(size));
	}
	else if (mode <= 1) {                                  // ADDX
		do_xop(c, size, rn, reg, mode == 1, do_addx);
	}
	else {                                             // Dn + <ea> -> <ea>
		uint32_t a = c->ea_addr(mode, reg, size);
		uint32_t v = c->ea_read_addr(mode, reg, size, a);
		uint32_t r = do_add(c, v, c->dar[rn], size);
		if (size == 0) c->write8(a, r); else if (size == 1) c->write16(a, r); else c->write32(a, r);
	}
}
// 0x9 block: SUB (Dn-<ea>->Dn / <ea>-Dn-><ea>), SUBA (opmode 3/7), SUBX (opmode 4/5/6, ea-mode<=1)
static void op_sub(cpu_m68000* c) {
	uint16_t w = c->ir; int rn = (w >> 9) & 7; int op = (w >> 6) & 7; int mode = (w >> 3) & 7, reg = w & 7;
	if (op == 3 || op == 7) {                                  // SUBA.W / SUBA.L (no flags)
		int size = (op == 3) ? 1 : 2;
		uint32_t v = c->ea_read(mode, reg, size); if (size == 1) v = sext16(v);
		c->dar[8 + rn] -= v;
		return;
	}
	int size = op & 3;
	if (op < 4) {                                            // Dn - <ea> -> Dn
		uint32_t v = c->ea_read(mode, reg, size);
		uint32_t r = do_sub(c, c->dar[rn], v, size);
		c->dar[rn] = (c->dar[rn] & ~szmask(size)) | (r & szmask(size));
	}
	else if (mode <= 1) {                                  // SUBX
		do_xop(c, size, rn, reg, mode == 1, do_subx);
	}
	else {                                             // <ea> - Dn -> <ea>
		uint32_t a = c->ea_addr(mode, reg, size);
		uint32_t v = c->ea_read_addr(mode, reg, size, a);
		uint32_t r = do_sub(c, v, c->dar[rn], size);
		if (size == 0) c->write8(a, r); else if (size == 1) c->write16(a, r); else c->write32(a, r);
	}
}
// Bit op (BTST/BCHG/BCLR/BSET). type 0..3. Dn dest -> long (bit mod 32); memory -> byte (bit mod 8).
static void do_bitop(cpu_m68000* c, int type, int bitnum, int mode, int reg) {
	if (mode == 0) {
		int b = bitnum & 31; uint32_t mask = 1u << b;
		c->flag_z = (c->dar[reg] & mask) ? 0 : 1;
		if (type == 1) c->dar[reg] ^= mask; else if (type == 2) c->dar[reg] &= ~mask; else if (type == 3) c->dar[reg] |= mask;
			if (type != 0 && b < 16) c->cycles_left += 2;   // table holds the manual maximum; SingleStepTests data shows 2 clocks less for bit numbers 0-15
	}
	else if (type == 0) {                              // BTST: read-only; allows #imm and d(PC) sources
		uint8_t v = (uint8_t)c->ea_read(mode, reg, 0);
		c->flag_z = (v & (1u << (bitnum & 7))) ? 0 : 1;
	}
	else {                                         // BCHG/BCLR/BSET: byte read-modify-write
		uint8_t mask = (uint8_t)(1u << (bitnum & 7));
		uint32_t a = c->ea_addr(mode, reg, 0); uint8_t v = (uint8_t)c->read8(a);
		c->flag_z = (v & mask) ? 0 : 1;
		if (type == 1) v ^= mask; else if (type == 2) v &= ~mask; else v |= mask;
		c->write8(a, v);
	}
}
static void do_mulu(cpu_m68000* c, int dn, int mode, int reg) {
	uint32_t v = c->ea_read(mode, reg, 1) & 0xffff;
	uint32_t r = (c->dar[dn] & 0xffff) * v; c->dar[dn] = r;
	c->flag_n = (r & 0x80000000u) ? 1 : 0; c->flag_z = r ? 0 : 1; c->flag_v = 0; c->flag_c = 0;
	c->cycles_left -= 2 * popcount16(v);                    // M68000 UM Table 8-4: 38 + 2n, n = number of 1 bits in the source
}
static void do_muls(cpu_m68000* c, int dn, int mode, int reg) {
	int32_t a = (int16_t)(c->dar[dn] & 0xffff), b = (int16_t)(c->ea_read(mode, reg, 1) & 0xffff);
	uint32_t r = (uint32_t)(a * b); c->dar[dn] = r;
	c->flag_n = (r & 0x80000000u) ? 1 : 0; c->flag_z = r ? 0 : 1; c->flag_v = 0; c->flag_c = 0;
	// M68000 UM Table 8-4: 38 + 2n, n = number of 01 / 10 transitions in the source with a 0 appended as LSB.
	const uint32_t src = (uint32_t)b & 0xffff;
	c->cycles_left -= 2 * popcount16((src << 1) ^ src);
}
// DIVU/DIVS timing: algorithm by Jorge Cwik, 2005, GPL v2 or later.
// Both return the instruction's clocks excluding the effective-address time
// (the table holds 140 / 158 + EA, the M68000 UM Table 8-4 maximum, and the handlers
// subtract the difference). Divisor must be non-zero.
static int divu_cycles(uint32_t dividend, uint16_t divisor) {
	if ((dividend >> 16) >= divisor) return 10;               // overflow detected early
	int count = 38;                                           // internal count, doubled at the end
	const uint32_t hdiv = (uint32_t)divisor << 16;
	for (int i = 0; i < 15; ++i) {
		const uint32_t top = dividend;
		dividend <<= 1;
		if (top & 0x80000000u) {
			dividend -= hdiv;                                 // bit shifted out: always subtract
		}
		else {
			count += 2;
			if (dividend >= hdiv) { dividend -= hdiv; count -= 1; }
		}
	}
	return count * 2;                                         // 76..136
}
static int divs_cycles(int32_t dividend, int16_t divisor) {
	int count = 6;
	if (dividend < 0) ++count;
	const uint64_t adividend = dividend < 0 ? (uint64_t)(-(int64_t)dividend) : (uint64_t)dividend;
	const uint64_t adivisor = divisor < 0 ? (uint64_t)(-(int64_t)divisor) : (uint64_t)divisor;
	if ((adividend >> 16) >= adivisor) return (count + 2) * 2;   // absolute overflow
	uint32_t aquot = (uint32_t)(adividend / adivisor);
	count += 55;
	if (divisor >= 0) count += (dividend >= 0) ? -1 : 1;
	for (int i = 0; i < 15; ++i) {
		if (!(aquot & 0x8000u)) ++count;
		aquot <<= 1;
	}
	return count * 2;                                         // 120..156
}
// Overflow flags as in current MAME; Motorola documents N/Z as undefined.
// MAME's cycle-exact 68000 core (src/devices/cpu/m68000/m68000.h, alu_over + sr_nzvc)
// sets N=1, Z=0, V=1, C=0 on both DIVU and DIVS overflow (including DIVS 0x80000000 / -1).
static void div_overflow_flags(cpu_m68000* c) { c->flag_n = 1; c->flag_z = 0; c->flag_v = 1; c->flag_c = 0; }
static void do_divu(cpu_m68000* c, int dn, int mode, int reg) {
	uint32_t divisor = c->ea_read(mode, reg, 1) & 0xffff;
	if (divisor == 0) { raise_exc(c, 5, 38 + ea_time(mode, reg, false)); return; }   // zero divide (vector 5)
	uint32_t dividend = c->dar[dn], q = dividend / divisor, rem = dividend % divisor;
	c->cycles_left -= divu_cycles(dividend, (uint16_t)divisor) - 140;   // exact time replaces the table maximum
	if (q > 0xffff) { div_overflow_flags(c); return; }  // overflow: Dn unchanged
	c->dar[dn] = (rem << 16) | (q & 0xffff);
	c->flag_n = (q & 0x8000) ? 1 : 0; c->flag_z = (q & 0xffff) ? 0 : 1; c->flag_v = 0; c->flag_c = 0;
}
static void do_divs(cpu_m68000* c, int dn, int mode, int reg) {
	int32_t divisor = (int16_t)(c->ea_read(mode, reg, 1) & 0xffff);
	if (divisor == 0) { raise_exc(c, 5, 38 + ea_time(mode, reg, false)); return; }
	int32_t dividend = (int32_t)c->dar[dn];
	c->cycles_left -= divs_cycles(dividend, (int16_t)divisor) - 158;   // exact time replaces the table maximum
	if ((uint32_t)dividend == 0x80000000u && divisor == -1) { div_overflow_flags(c); return; }
	int32_t q = dividend / divisor, rem = dividend % divisor;
	if (q > 32767 || q < -32768) { div_overflow_flags(c); return; }
	c->dar[dn] = ((uint32_t)(rem & 0xffff) << 16) | ((uint32_t)q & 0xffff);
	c->flag_n = (q & 0x8000) ? 1 : 0; c->flag_z = (q & 0xffff) ? 0 : 1; c->flag_v = 0; c->flag_c = 0;
}
// BCD helpers (ABCD, SBCD, NBCD). Algorithm: do a binary add or subtract of the two bytes and X, noting the carry out of
// the low digit; then decimal-adjust the low digit by +/-6 and the high digit by +/-0x60 when the conditions below say so.
// Z is sticky, N is bit 7 of the result, V flags the adjust steps flipping bit 7. The behavior, including V/N and
// non-BCD operands, matches the real chip as documented by fx68k and the SingleStepTests data (checked exhaustively).
static uint32_t bcd_op(cpu_m68000* c, bool add, uint32_t dst, uint32_t src) {
	const uint32_t d = dst & 0xff, s = src & 0xff, x_in = c->flag_x ? 1u : 0u;

	// Step 1: plain binary add or subtract of the bytes and X. Bit 8 of the 9-bit sum is the carry (or borrow).
	const uint32_t sum = add ? d + s + x_in : d - s - x_in;
	const uint32_t byte_sum = sum & 0xff;
	const uint32_t binary_carry = (sum >> 8) & 1;
	const bool low_carry = ((d ^ s ^ sum) & 0x10) != 0;       // carry (or borrow) across the digit boundary

	// Step 2: low digit. Add 6 (or subtract 6) when it carried or, for addition, when it is not a decimal digit.
	const bool low_not_digit = (byte_sum & 0x0f) > 9;
	const bool adj_lo = low_carry || (add && low_not_digit);
	const uint32_t after_lo = (add ? byte_sum + (adj_lo ? 6u : 0u) : byte_sum - (adj_lo ? 6u : 0u)) & 0x1ff;

	// Step 3: high digit, same idea with 0x60. Subtraction adjusts only if the binary step borrowed.
	// For addition the high digit also needs it when it is not a decimal digit or step 2 carried out of bit 7.
	const bool high_not_digit = ((after_lo >> 4) & 0x0f) > 9;
	const bool adj_hi = binary_carry != 0 || (add && (high_not_digit || (after_lo & 0x100) != 0));
	const uint32_t after_hi = (add ? after_lo + (adj_hi ? 0x60u : 0u) : after_lo - (adj_hi ? 0x60u : 0u)) & 0x1ff;

	const uint32_t result = after_hi & 0xff;
	const uint32_t carry_out = ((after_hi >> 8) & 1) | binary_carry;
	// V: the adjust steps changed bit 7 in the overflow direction (addition sets it, subtraction clears it).
	const uint32_t flipped = add ? (after_hi & ~byte_sum) : (~after_hi & byte_sum);

	c->flag_x = c->flag_c = (uint8_t)carry_out;
	c->flag_v = (uint8_t)((flipped >> 7) & 1);
	c->flag_n = (uint8_t)((result >> 7) & 1);
	if (result) c->flag_z = 0;                                // Z is sticky: only ever cleared
	return result;
}
static uint32_t do_abcd(cpu_m68000* c, uint32_t dst, uint32_t src) { return bcd_op(c, true, dst, src); }
static uint32_t do_sbcd(cpu_m68000* c, uint32_t dst, uint32_t src) { return bcd_op(c, false, dst, src); }
// MOVEP Dn <-> alternate bytes at d(An). opmode 100=W m->r,101=L m->r,110=W r->m,111=L r->m.
static void op_movep(cpu_m68000* c) {
	uint16_t w = c->ir; int dn = (w >> 9) & 7; int opmode = (w >> 6) & 7; int an = w & 7;
	int16_t disp = (int16_t)c->fetch16(); uint32_t base = c->dar[8 + an] + disp;
	bool islong = (opmode & 1), toMem = (opmode & 2);
	if (toMem) {
		if (islong) { c->write8(base, (c->dar[dn] >> 24) & 0xff); c->write8(base + 2, (c->dar[dn] >> 16) & 0xff); c->write8(base + 4, (c->dar[dn] >> 8) & 0xff); c->write8(base + 6, c->dar[dn] & 0xff); }
		else { c->write8(base, (c->dar[dn] >> 8) & 0xff); c->write8(base + 2, c->dar[dn] & 0xff); }
	}
	else {
		if (islong) { uint32_t v = (c->read8(base) << 24) | (c->read8(base + 2) << 16) | (c->read8(base + 4) << 8) | c->read8(base + 6); c->dar[dn] = v; }
		else { uint32_t v = (c->read8(base) << 8) | c->read8(base + 2); c->dar[dn] = (c->dar[dn] & 0xffff0000u) | v; }
	}
}
// 0x8 block: OR (data dir). DIVU/DIVS (op 3/7) and SBCD (op4, ea-mode<=1) -> later batches.
static void op_or(cpu_m68000* c) {
	uint16_t w = c->ir; int dn = (w >> 9) & 7; int op = (w >> 6) & 7; int mode = (w >> 3) & 7, reg = w & 7;
	if (op == 3) { do_divu(c, dn, mode, reg); return; }                 // DIVU.W
	if (op == 7) { do_divs(c, dn, mode, reg); return; }                 // DIVS.W
	int size = op & 3;
	if (op < 4) {                                                     // <ea> | Dn -> Dn
		uint32_t v = c->ea_read(mode, reg, size);
		uint32_t r = (c->dar[dn] | v) & szmask(size); setNZ(c, r, size);
		c->dar[dn] = (c->dar[dn] & ~szmask(size)) | r;
	}
	else {
		if (op == 4 && mode <= 1) {                                     // SBCD Dy,Dx (mode0) / -(Ay),-(Ax) (mode1)
			int rx = dn, ry = reg;
			if (mode == 0) { uint32_t r = do_sbcd(c, c->dar[rx] & 0xff, c->dar[ry] & 0xff); c->dar[rx] = (c->dar[rx] & ~0xffu) | r; }
			else {
				c->dar[8 + ry] -= (ry == 7 ? 2 : 1); uint32_t s = c->read8(c->dar[8 + ry]);
				c->dar[8 + rx] -= (rx == 7 ? 2 : 1); uint32_t d = c->read8(c->dar[8 + rx]);
				uint32_t r = do_sbcd(c, d, s); c->write8(c->dar[8 + rx], (uint8_t)r);
			}
			return;
		}
		if (mode <= 1) { op_illegal(c); return; }                     // op5/6 with reg-direct ea = illegal
		uint32_t a = c->ea_addr(mode, reg, size); uint32_t v = c->ea_read_addr(mode, reg, size, a);
		uint32_t r = (v | c->dar[dn]) & szmask(size); setNZ(c, r, size);
		if (size == 0)c->write8(a, r); else if (size == 1)c->write16(a, r); else c->write32(a, r);
	}
}
// 0xC block: AND (data dir), EXG (op5 mode0/1, op6 mode1). MULU/MULS (3/7), ABCD (op4) -> later.
static void op_and(cpu_m68000* c) {
	uint16_t w = c->ir; int dn = (w >> 9) & 7; int op = (w >> 6) & 7; int mode = (w >> 3) & 7, reg = w & 7;
	if (op == 3) { do_mulu(c, dn, mode, reg); return; }                 // MULU.W
	if (op == 7) { do_muls(c, dn, mode, reg); return; }                 // MULS.W
	if (op == 5 && (mode == 0 || mode == 1)) {                              // EXG Dx,Dy / Ax,Ay
		if (mode == 0) { uint32_t t = c->dar[dn]; c->dar[dn] = c->dar[reg]; c->dar[reg] = t; }
		else { uint32_t t = c->dar[8 + dn]; c->dar[8 + dn] = c->dar[8 + reg]; c->dar[8 + reg] = t; }
		return;
	}
	if (op == 6 && mode == 1) {                                        // EXG Dx,Ay
		uint32_t t = c->dar[dn]; c->dar[dn] = c->dar[8 + reg]; c->dar[8 + reg] = t;
		return;
	}
	int size = op & 3;
	if (op < 4) {                                                     // <ea> & Dn -> Dn
		uint32_t v = c->ea_read(mode, reg, size);
		uint32_t r = (c->dar[dn] & v) & szmask(size); setNZ(c, r, size);
		c->dar[dn] = (c->dar[dn] & ~szmask(size)) | r;
	}
	else {
		if (op == 4 && mode <= 1) {                                     // ABCD Dy,Dx (mode0) / -(Ay),-(Ax) (mode1)
			int rx = dn, ry = reg;
			if (mode == 0) { uint32_t r = do_abcd(c, c->dar[rx] & 0xff, c->dar[ry] & 0xff); c->dar[rx] = (c->dar[rx] & ~0xffu) | r; }
			else {
				c->dar[8 + ry] -= (ry == 7 ? 2 : 1); uint32_t s = c->read8(c->dar[8 + ry]);
				c->dar[8 + rx] -= (rx == 7 ? 2 : 1); uint32_t d = c->read8(c->dar[8 + rx]);
				uint32_t r = do_abcd(c, d, s); c->write8(c->dar[8 + rx], (uint8_t)r);
			}
			return;
		}
		if (mode <= 1) { op_illegal(c); return; }                     // op5/6 with reg-direct ea = illegal
		uint32_t a = c->ea_addr(mode, reg, size); uint32_t v = c->ea_read_addr(mode, reg, size, a);
		uint32_t r = (v & c->dar[dn]) & szmask(size); setNZ(c, r, size);
		if (size == 0)c->write8(a, r); else if (size == 1)c->write16(a, r); else c->write32(a, r);
	}
}
// 0xB block: CMP (op0/1/2), CMPA (op3/7), CMPM (op4/5/6 & ea-mode==1), EOR (op4/5/6 else).
static void op_cmpeor(cpu_m68000* c) {
	uint16_t w = c->ir; int dn = (w >> 9) & 7; int op = (w >> 6) & 7; int mode = (w >> 3) & 7, reg = w & 7;
	if (op == 3 || op == 7) {                                           // CMPA.W/.L (32-bit compare)
		int size = (op == 3) ? 1 : 2; uint32_t v = c->ea_read(mode, reg, size); if (size == 1) v = sext16(v);
		do_cmp(c, c->dar[8 + dn], v, 2);
		return;
	}
	int size = op & 3;
	if (op < 4) {                                                     // CMP <ea>,Dn
		uint32_t v = c->ea_read(mode, reg, size);
		do_cmp(c, c->dar[dn], v, size);
	}
	else if (mode == 1) {                                           // CMPM (Ay)+,(Ax)+
		uint32_t sv = c->ea_read(3, reg, size);
		uint32_t dv = c->ea_read(3, dn, size);
		do_cmp(c, dv, sv, size);
	}
	else {                                                      // EOR Dn,<ea>
		uint32_t a = 0, v;
		if (mode == 0) v = c->dar[reg] & szmask(size);
		else { a = c->ea_addr(mode, reg, size); v = c->ea_read_addr(mode, reg, size, a); }
		uint32_t r = (v ^ c->dar[dn]) & szmask(size); setNZ(c, r, size);
		if (mode == 0) c->dar[reg] = (c->dar[reg] & ~szmask(size)) | r;
		else { if (size == 0)c->write8(a, r); else if (size == 1)c->write16(a, r); else c->write32(a, r); }
	}
}
// 0x0 block: immediate ALU (ORI/ANDI/SUBI/ADDI/EORI/CMPI) + ORI/ANDI/EORI to CCR/SR.
// Static/dynamic bit ops and MOVEP route to op_illegal for now (later batch).
static void op_imm0(cpu_m68000* c) {
	uint16_t w = c->ir; int op = (w >> 9) & 7; int size = (w >> 6) & 3; int mode = (w >> 3) & 7, reg = w & 7;
	if (w & 0x0100) {                                                 // dynamic bit op (or MOVEP if mode==1)
		if (mode == 1) { op_movep(c); return; }                      // MOVEP Dn<->d(An)
		do_bitop(c, (w >> 6) & 3, (int)c->dar[(w >> 9) & 7], mode, reg); return;
	}
	if (op == 4) {                                                    // static bit op (#bit follows opcode)
		int type = (w >> 6) & 3; int bitnum = (int)(c->fetch16() & 0xff);
		do_bitop(c, type, bitnum, mode, reg); return;
	}
	if (op == 7) { op_illegal(c); return; }
	if (mode == 7 && reg == 4 && (op == 0 || op == 1 || op == 5)) {               // ORI/ANDI/EORI to CCR/SR
		uint16_t imm = (uint16_t)c->fetch16();
		if (size == 1) {                                              // to SR (privileged)
			if (!c->s_flag) { c->pc = c->ppc; raise_exc(c, 8, 34); return; }
			uint16_t sr = c->make_sr();
			uint16_t r = (op == 0) ? (sr | imm) : (op == 1) ? (sr & imm) : (sr ^ imm);
			c->set_sr(r);
		}
		else {                                                  // to CCR (byte)
			uint8_t ccr = (uint8_t)(c->make_sr() & 0x1F), i8 = (uint8_t)(imm & 0xFF);
			uint8_t r = (op == 0) ? (ccr | i8) : (op == 1) ? (ccr & i8) : (ccr ^ i8);
			c->set_ccr((uint8_t)(r & 0x1F));
		}
		return;
	}
	if (size == 3) { op_illegal(c); return; }                        // size 11 illegal for immediate ALU ops
	uint32_t imm;
	if (size == 0) imm = c->fetch16() & 0xff; else if (size == 1) imm = c->fetch16() & 0xffff; else imm = c->fetch32();
	if (op == 6) {                                                    // CMPI #,<ea>
		uint32_t v = c->ea_read(mode, reg, size);
		do_cmp(c, v, imm, size);
		return;
	}
	uint32_t a = 0, v;
	if (mode == 0) v = c->dar[reg] & szmask(size);
	else { a = c->ea_addr(mode, reg, size); v = c->ea_read_addr(mode, reg, size, a); }
	uint32_t r;
	switch (op) {
	case 0: r = (v | imm) & szmask(size); setNZ(c, r, size); break;     // ORI
	case 1: r = (v & imm) & szmask(size); setNZ(c, r, size); break;     // ANDI
	case 2: r = do_sub(c, v, imm, size); break;                       // SUBI
	case 3: r = do_add(c, v, imm, size); break;                       // ADDI
	case 5: r = (v ^ imm) & szmask(size); setNZ(c, r, size); break;     // EORI
	default: op_illegal(c); return;
	}
	if (mode == 0) c->dar[reg] = (c->dar[reg] & ~szmask(size)) | r;
	else { if (size == 0)c->write8(a, r); else if (size == 1)c->write16(a, r); else c->write32(a, r); }
}
static bool cond_true(cpu_m68000* c, int cc) {
	bool C = c->flag_c, Z = c->flag_z, N = c->flag_n, V = c->flag_v;
	switch (cc) {
	case 0:return true; case 1:return false;
	case 2:return !C && !Z; case 3:return C || Z; case 4:return !C; case 5:return C;
	case 6:return !Z; case 7:return Z; case 8:return !V; case 9:return V;
	case 10:return !N; case 11:return N; case 12:return N == V; case 13:return N != V;
	case 14:return !Z && (N == V); case 15:return Z || (N != V);
	} return false;
}
static void op_bcc(cpu_m68000* c) {
	uint16_t w = c->ir; int cc = (w >> 8) & 0xF; int32_t disp = (int8_t)(w & 0xff);
	uint32_t base = c->pc;                  // PC already past opcode word
	if ((w & 0xff) == 0) { disp = (int16_t)c->fetch16(); }
	if (cc == 1) { // BSR
		uint32_t ret = c->pc; c->dar[15] -= 4; c->write32(c->dar[15], ret);
		c->pc = base + disp; c->check_jump(10, c->pc); return;    // odd target: faults after the push (2 idle + 8); BSR stacks the target
	}
	if (cond_true(c, cc)) { c->pc = base + disp; c->check_jump(2, c->ppc + 2); }   // odd target: the prefetch faults after 2 idle clocks
	else c->cycles_left -= ((w & 0xff) == 0 ? 2 : -2);      // M68000 UM Table 8-9: not taken is 12 (word) / 8 (byte) against the table's 10
}
// 0x5 block: ADDQ/SUBQ (#data 1-8) and (size==3) Scc / DBcc.
static void op_5(cpu_m68000* c) {
	uint16_t w = c->ir; int size = (w >> 6) & 3; int mode = (w >> 3) & 7, reg = w & 7;
	if (size == 3) {
		int cc = (w >> 8) & 0xF;
		if (mode == 1) {                                // DBcc Dn,disp
			uint32_t base = c->pc; int16_t disp = (int16_t)c->fetch16();
			if (cond_true(c, cc)) { c->cycles_left -= 2; return; }    // condition true -> terminate (M68000 UM Table 8-9: 12 against the table's 10)
			uint16_t cnt = (uint16_t)(c->dar[reg] & 0xffff); cnt--;
			const uint32_t target = base + (uint32_t)(int32_t)disp;
			if (cnt != 0xffff && (target & 1)) c->fetch_address_error(target, 2, c->ppc + 4);   // odd target: faults before Dn is written
			c->dar[reg] = (c->dar[reg] & 0xffff0000u) | cnt;
			if (cnt != 0xffff) c->pc = target;
			else c->cycles_left -= 4;                                 // counter expired: 14
			return;
		}
		uint32_t r = cond_true(c, cc) ? 0xFFu : 0x00u;   // Scc <ea> (byte)
		if (mode == 0) { c->dar[reg] = (c->dar[reg] & ~0xffu) | r; if (r) c->cycles_left -= 2; }   // M68000 UM Table 8-6: register true is 6 against the table's 4
		else { uint32_t a = c->ea_addr(mode, reg, 0); c->write8(a, r); }
		return;
	}
	int data = (w >> 9) & 7; if (data == 0) data = 8;
	bool sub = (w >> 8) & 1;
	if (mode == 1) {                                    // ADDQ/SUBQ #,An : full 32-bit, no flags
		if (sub) c->dar[8 + reg] -= data; else c->dar[8 + reg] += data;
		return;
	}
	uint32_t a = 0, v;
	if (mode == 0) v = c->dar[reg] & szmask(size);
	else { a = c->ea_addr(mode, reg, size); v = c->ea_read_addr(mode, reg, size, a); }
	uint32_t r = sub ? do_sub(c, v, data, size) : do_add(c, v, data, size);
	if (mode == 0) c->dar[reg] = (c->dar[reg] & ~szmask(size)) | (r & szmask(size));
	else { if (size == 0)c->write8(a, r); else if (size == 1)c->write16(a, r); else c->write32(a, r); }
}
// 0x7 block: MOVEQ #data8,Dn (sign-extended to 32 bits; N/Z set, V=C=0, X untouched).
static void op_moveq(cpu_m68000* c) {
	uint16_t w = c->ir;
	if (w & 0x0100) { op_illegal(c); return; }          // bit 8 must be 0
	int dn = (w >> 9) & 7; uint32_t v = sext8(w & 0xff);
	c->dar[dn] = v;
	c->flag_n = (v & 0x80000000u) ? 1 : 0; c->flag_z = v ? 0 : 1; c->flag_v = 0; c->flag_c = 0;
}
// 0xE block: shifts/rotates. Register form (size 0/1/2) shifts a Dn by an immediate
// (1-8) or Dn-mod-64 count; memory form (size==3) shifts <ea>.w by 1.
static void op_E(cpu_m68000* c) {
	uint16_t w = c->ir; int size = (w >> 6) & 3;
	if (size == 3) {                               // memory shift by 1 (word)
		int type = (w >> 9) & 3; int dir = (w >> 8) & 1; int mode = (w >> 3) & 7, reg = w & 7;
		uint32_t a = c->ea_addr(mode, reg, 1); uint16_t v = (uint16_t)c->read16(a);
		uint16_t r = (uint16_t)do_shift(c, v, 1, 1, type, dir);
		c->write16(a, r);
		return;
	}
	int dir = (w >> 8) & 1; int useReg = (w >> 5) & 1; int type = (w >> 3) & 3; int reg = w & 7;
	int cnt = useReg ? (int)(c->dar[(w >> 9) & 7] & 63) : (((w >> 9) & 7) == 0 ? 8 : ((w >> 9) & 7));
	uint32_t r = do_shift(c, c->dar[reg], cnt, size, type, dir);
	c->dar[reg] = (c->dar[reg] & ~szmask(size)) | (r & szmask(size));
	c->cycles_left -= 2 * cnt;                      // M68000 UM Table 8-7: register shift is 6 (B/W) or 8 (L) + 2n, n = count applied
}
static uint32_t comp_negx(cpu_m68000* c, uint32_t v, int s) { return do_subx(c, 0, v, s); }
// MOVEM: register list <-> memory. dir 0=reg->mem, 1=mem->reg. word transfers to regs sign-extend.
static void op_movem(cpu_m68000* c) {
	uint16_t w = c->ir; int dir = (w >> 10) & 1; int size = ((w >> 6) & 1) ? 2 : 1; int mode = (w >> 3) & 7, reg = w & 7;
	uint16_t mask = (uint16_t)c->fetch16(); int inc = (size == 2 ? 4 : 2);
	if (dir == 0) {                                       // registers -> memory
		if (mode == 4) {                                  // -(An): predecrement, reversed mask (bit0=A7)
			uint32_t a = c->dar[8 + reg];
			for (int i = 0; i < 16; i++) if (mask & (1 << i)) { int rn = 15 - i; a -= inc; if (size == 2) c->write32(a, c->dar[rn]); else c->write16(a, c->dar[rn] & 0xffff); }
			c->dar[8 + reg] = a;
		}
		else {
			uint32_t a = c->ea_addr(mode, reg, size);
			for (int i = 0; i < 16; i++) if (mask & (1 << i)) { if (size == 2) c->write32(a, c->dar[i]); else c->write16(a, c->dar[i] & 0xffff); a += inc; }
		}
	}
	else {                                          // memory -> registers
		uint32_t a; bool post = (mode == 3);
		a = post ? c->dar[8 + reg] : c->ea_addr(mode, reg, size);
		for (int i = 0; i < 16; i++) if (mask & (1 << i)) { uint32_t v = (size == 2 ? c->read32(a) : sext16(c->read16(a))); c->dar[i] = v; a += inc; }
		if (post) c->dar[8 + reg] = a;
	}
	// M68000 UM Table 8-10: n registers moved cost 4n (word) / 8n (long) on top of the table base.
	c->cycles_left -= popcount16(mask) * (size == 2 ? 8 : 4);
}
static void op_chk(cpu_m68000* c) {
	uint16_t w = c->ir; int dn = (w >> 9) & 7; int mode = (w >> 3) & 7, reg = w & 7;
	int16_t bound = (int16_t)c->ea_read(mode, reg, 1);
	int16_t val = (int16_t)(c->dar[dn] & 0xffff);
	// Trap taken, replacing the table's 10 + EA. SingleStepTests data, and fx68k tests N|V of the second subtraction (nv branch): Dn > bound is 38 + EA (the manual's Table 8-14 prints 40 + EA);
	// Dn < 0 is 40 + EA, except when the 16-bit result of (bound - Dn) is negative (Dn above the bound, or the subtraction overflows,
	// e.g. Dn = C367, bound = 55E0): the chip then takes the upper-bound path and the time is 38 + EA. The flags still follow Dn < 0.
	const int ea_t = ea_time(mode, reg, false);
	if (val < 0) { c->flag_n = 1; c->flag_z = 0; c->flag_v = 0; c->flag_c = 0; raise_exc(c, 6, ((int16_t)(uint16_t)(bound - val) < 0 ? 38 : 40) + ea_t); return; }
	if (val > bound) { c->flag_n = 0; c->flag_z = 0; c->flag_v = 0; c->flag_c = 0; raise_exc(c, 6, 38 + ea_t); return; }
	c->flag_n = 0; c->flag_z = 0; c->flag_v = 0; c->flag_c = 0;   // no trap: N, Z, V, C end up clear, X kept (suite data; the manual calls them undefined)
}
// 0x4 block dispatcher (everything not already claimed by NEG/NOT/CLR/TST/LEA/TRAP/RTE/NOP/RTS).
static void op_4(cpu_m68000* c) {
	uint16_t w = c->ir; int mode = (w >> 3) & 7, reg = w & 7;
	switch (w) {
	case 0x4E70:                                                                                           // RESET
		if (!c->s_flag) { c->pc = c->ppc; raise_exc(c, 8, 34); return; }
		c->note_reset_instr();
		return;
	case 0x4E71: return;                                                                                   // NOP
	case 0x4E72: {
		uint16_t imm = (uint16_t)c->fetch16(); if (!c->s_flag) { c->pc = c->ppc; raise_exc(c, 8, 34); return; }
		c->set_sr(imm); c->stopped = true; return;
	}                          // STOP
	case 0x4E76: if (c->flag_v) raise_exc(c, 7, 34);     // TRAPV: trap total 34, no trap 4 (the table)
			   return;                   // TRAPV
	case 0x4E77: {
		uint16_t cc = (uint16_t)c->read16(c->dar[15]); c->dar[15] += 2;                            // RTR
		uint32_t np = c->read32(c->dar[15]); c->dar[15] += 4; c->set_ccr((uint8_t)(cc & 0x1F)); c->pc = np; c->check_jump(12, c->ppc + 2); return;
	}
	case 0x4AFC: op_illegal(c); return;                                                                  // ILLEGAL
	}
	if ((w & 0xFFF8) == 0x4E50) {
		int an = w & 7; int16_t d = (int16_t)c->fetch16();                                    // LINK An,#d
		const uint32_t old_an = c->dar[8 + an];                          // LINK A7 pushes the original A7 (SingleStepTests data), not A7-4
		c->dar[15] -= 4; c->write32(c->dar[15], old_an); c->dar[8 + an] = c->dar[15]; c->dar[15] += d; return;
	}
	if ((w & 0xFFF8) == 0x4E58) { int an = w & 7; const uint32_t a = c->dar[8 + an]; uint32_t v = c->read32(a); c->dar[15] = a + 4; c->dar[8 + an] = v; return; } // UNLK (read first: an odd An faults before SP changes; load after SP inc -> correct for A7)
	if ((w & 0xFFF8) == 0x4E60) { if (!c->s_flag) { c->pc = c->ppc; raise_exc(c, 8, 34); return; } c->sp_other = c->dar[8 + (w & 7)]; return; } // MOVE An,USP
	if ((w & 0xFFF8) == 0x4E68) { if (!c->s_flag) { c->pc = c->ppc; raise_exc(c, 8, 34); return; } c->dar[8 + (w & 7)] = c->sp_other; return; } // MOVE USP,An
	// JMP / JSR to an odd target: the target prefetch faults once the address is formed (table time less the
	// two prefetches); JSR has not pushed its return address yet (SingleStepTests data).
	if ((w & 0xFFC0) == 0x4EC0) { c->pc = c->ea_addr(mode, reg, 0); c->check_jump(s_cycles[w] - 8, c->ppc + 2); return; }                 // JMP
	if ((w & 0xFFC0) == 0x4E80) {
		uint32_t a = c->ea_addr(mode, reg, 0);
		if (a & 1) c->fetch_address_error(a, s_cycles[w] - 16, c->pc);   // stacks the PC past the extension words
		c->dar[15] -= 4; c->write32(c->dar[15], c->pc); c->pc = a; return;
	} // JSR
	if ((w & 0xF1C0) == 0x4180) { op_chk(c); return; }                                                            // CHK <ea>,Dn
	if ((w & 0xFFC0) == 0x40C0) {
		uint16_t sr = c->make_sr();                                                       // MOVE from SR (unprivileged on 68000)
		if (mode == 0) c->dar[reg] = (c->dar[reg] & 0xffff0000u) | sr;
		else {
			uint32_t a = c->ea_addr(mode, reg, 1);
			if ((a & 1) && c->address_errors_strict()) c->data_address_error(a, false, false);   // the chip reads the destination first: an odd address faults as a read
			c->write16(a, sr);
		}
		return;
	}
	if ((w & 0xFFC0) == 0x44C0) { uint16_t v = (uint16_t)c->ea_read(mode, reg, 1); c->set_ccr((uint8_t)(v & 0x1F)); return; } // MOVE to CCR
	if ((w & 0xFFC0) == 0x46C0) { if (!c->s_flag) { c->pc = c->ppc; raise_exc(c, 8, 34); return; } uint16_t v = (uint16_t)c->ea_read(mode, reg, 1); c->set_sr(v); return; } // MOVE to SR
	if ((w & 0xFF00) == 0x4000 && ((w >> 6) & 3) != 3) { do_unary(c, (w >> 6) & 3, true, comp_negx); return; }                 // NEGX.b/w/l
	if ((w & 0xFFC0) == 0x4800) {                                                                                  // NBCD <ea>.b
		uint32_t a = 0, dst; if (mode == 0) dst = c->dar[reg] & 0xff; else { a = c->ea_addr(mode, reg, 0); dst = c->read8(a); }
		uint32_t res = do_sbcd(c, 0, dst);                                                                          // 0 - dst - X
		if (mode == 0) c->dar[reg] = (c->dar[reg] & ~0xffu) | res; else c->write8(a, (uint8_t)res);
		return;
	}
	if ((w & 0xFFF8) == 0x4840) {
		int r = w & 7; uint32_t v = ((c->dar[r] >> 16) & 0xffff) | ((c->dar[r] << 16) & 0xffff0000u);   // SWAP Dn
		c->dar[r] = v; c->flag_n = (v & 0x80000000u) ? 1 : 0; c->flag_z = v ? 0 : 1; c->flag_v = 0; c->flag_c = 0; return;
	}
	if ((w & 0xFFC0) == 0x4840) { uint32_t a = c->ea_addr(mode, reg, 0); c->dar[15] -= 4; c->write32(c->dar[15], a); return; } // PEA
	if ((w & 0xFFF8) == 0x4880) {
		int r = w & 7; uint32_t v = sext8(c->dar[r] & 0xff);                                    // EXT.W
		c->dar[r] = (c->dar[r] & 0xffff0000u) | (v & 0xffff); c->flag_n = (v & 0x8000) ? 1 : 0; c->flag_z = (v & 0xffff) ? 0 : 1; c->flag_v = 0; c->flag_c = 0; return;
	}
	if ((w & 0xFFF8) == 0x48C0) {
		int r = w & 7; uint32_t v = sext16(c->dar[r] & 0xffff);                                 // EXT.L
		c->dar[r] = v; c->flag_n = (v & 0x80000000u) ? 1 : 0; c->flag_z = v ? 0 : 1; c->flag_v = 0; c->flag_c = 0; return;
	}
	if ((w & 0xFB80) == 0x4880) { op_movem(c); return; }                                                          // MOVEM
	if ((w & 0xFFC0) == 0x4AC0) {
		if (mode == 0) { uint8_t v = c->dar[reg] & 0xff; c->flag_n = (v & 0x80) ? 1 : 0; c->flag_z = v ? 0 : 1; c->flag_v = 0; c->flag_c = 0; c->dar[reg] = (c->dar[reg] & ~0xffu) | (v | 0x80); } // TAS
		else { uint32_t a = c->ea_addr(mode, reg, 0); uint8_t v = (uint8_t)c->read8(a); c->flag_n = (v & 0x80) ? 1 : 0; c->flag_z = v ? 0 : 1; c->flag_v = 0; c->flag_c = 0; c->write8(a, (uint8_t)(v | 0x80)); } return;
	}
	op_illegal(c);
}
static void op_nop(cpu_m68000*) {}
static void op_rts(cpu_m68000* c) { c->pc = c->read32(c->dar[15]); c->dar[15] += 4; c->check_jump(8, c->ppc + 2); }
static void op_illegal(cpu_m68000* c) {
	c->pc = c->ppc;                    // exception stacks the opcode address
	int v = ((c->ir & 0xF000) == 0xA000) ? 10 : ((c->ir & 0xF000) == 0xF000) ? 11 : 4;
	raise_exc(c, v, 34);               // adds back the table time (0 for lines A/F), charges the 34 total
}
static void op_trap(cpu_m68000* c) { int n = c->ir & 0xF; raise_exc(c, 32 + n, 34); }
static void op_rte(cpu_m68000* c) {
	if (!c->s_flag) { c->pc = c->ppc; raise_exc(c, 8, 34); return; }   // privilege violation
	uint16_t sr = (uint16_t)c->read16(c->dar[15]); c->dar[15] += 2;
	uint32_t newpc = c->read32(c->dar[15]);        c->dar[15] += 4;
	c->set_sr(sr); c->pc = newpc;
	c->check_jump(12, c->ppc + 2);               // odd return address: faults with the popped SR already in place
}