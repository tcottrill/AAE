// -----------------------------------------------------------------------------
// Motorola MC68000 CPU Core
//
// This file is part of the AAE (Another Arcade Emulator) project. It is a
// from-scratch, per-instance C++ implementation of the original Motorola MC68000
// processor, written to replace the Musashi engine while matching the shape of
// the other AAE CPU cores (cpu_m6809, cpu_z80, cpu_i8080, cpu_i8085, cpu_6502).
//
// Design notes
// ------------
//   - ORIGINAL MC68000 ONLY. No 68008/010/020/030/040 instructions, addressing
//     modes, or registers (no VBR / SFC / DFC / caches / MSP).
//   - FULLY PER-INSTANCE. All CPU state lives in class members, so any number of
//     cores can run independently (cf. the old Musashi wrapper, which kept state
//     in C globals and aborted on a second instance). Construct as many as you
//     like.
//   - DROP-IN API. The public surface matches the previous Musashi wrapper
//     (ctor, reset/exec/get_ticks/end_timeslice, irq_line, set_irq_ack_callback,
//     GetPC/GetSP/GetSR/GetCpuNum) plus the legacy reset68k/exec68k/... aliases,
//     so existing AAE call sites compile unchanged.
//   - MEMORY. Uses the standard AAE handler-table interface (MemoryReadByte etc.
//     from deftypes.h). The core walks the caller-supplied tables; addresses are
//     masked to the 68000's 24-bit bus. 32-bit accesses are split into two 16-bit
//     accesses (correct for the 68000's 16-bit data bus). The core relays exactly
//     what the handlers return and never byte-swaps internally.
//   - DISPATCH. exec() indexes a shared 65536-entry function-pointer table
//     (s_optable). It is built once at startup by build_optable() from
//     bit-mask rules in cpu_m68000.cpp and shared by all instances;
//     per-instance state arrives through the cpu_m68000* argument to each
//     handler.
//   - TIMING. The documented MC68000 times (M68000 User's Manual, Section 8): a
//     65536-entry table (s_cycles, built at startup beside the dispatch table)
//     holds each opcode's instruction-plus-effective-address time and exec() charges
//     it before running the handler. Handlers add only the value-dependent extras
//     (MOVEM 4n/8n, shift 2n, MULU/MULS 2n, branch/DBcc/Scc outcomes); exceptions
//     charge their documented totals. The 'odometer' accumulates total cycles run;
//     get_ticks() exposes a resettable view.
//   - LOGGING. Routes through the engine logger (system/util/sys_log.h): a one-time
//     LOG_INFO init line and LOG_DEBUG traces on unhandled memory. Fault diagnostics,
//     written only on the fault paths (nothing on the normal path): the first address
//     error of each core instance at LOG_INFO (later ones at LOG_DEBUG, counted), one
//     LOG_INFO line each time the core halts (with the reason), and one LOG_INFO line
//     for the first trace exception. address_error_count() / halt_count() /
//     trace_count() expose the counts. Define CPU_M68000_NO_AAE_LOG to stub the
//     logger (used by the standalone test build).
//
// Trace
// -----
//   - TRACE (vector 9): when the T bit is set at the start of an instruction, the
//     CPU takes a trace exception (34 clocks, group 1/2 frame: PC of the next
//     instruction, SR with T still set) once the instruction completes. It is
//     taken at the next instruction boundary, before any pending interrupt, so a
//     trace and an interrupt stack in the chip's order. Illegal, line A/F and
//     privilege-violation instructions are not traced (they do not execute);
//     TRAP/TRAPV/CHK/divide-by-zero take their own exception first and then the
//     trace. The T bit that counts is the one at the start of the instruction, so
//     RTE / MOVE to SR setting T does not trace that instruction.
//
// Address error
// -------------
//   - Only in AddressErrorMode::Strict (see set_address_error_mode()); the default,
//     Warn, performs odd accesses misaligned as the older core did and logs them.
//   - ADDRESS ERROR (vector 3, group 0): a word or long access at an odd address
//     (data access, PC-relative operand, stack push/pop, or a jump / return /
//     exception vector to an odd address) aborts the instruction. Data accesses
//     throw cpu_m68000::address_fault from read16/read32/write16/write32; jumps
//     check their target. exec() catches the fault and builds the 7-word frame
//     (from the top: status word = IR bits 15-5 | R/W | function code, access
//     address (32 bits), IR, SR, PC), then vectors through $00C. The stacked PC,
//     the clocks spent before the abort (the frame itself adds 58 including the
//     aborted cycle), and the register side effects the aborted instruction
//     leaves behind follow the SingleStepTests m68000 data (MAME's microcoded
//     68000); see resolve_data_fault() in the .cpp. Byte accesses never fault.
//     An address error while building a group-0 frame (odd SSP, odd vector 3)
//     halts the CPU (double fault), as does an odd reset vector and any exception
//     or interrupt frame pushed to an odd SSP (its address error would fault on
//     the same stack). A halted core stays halted until reset().
//
// 2026-05-28  TC  Initial Musashi wrapper.
// 2026-05-30  TC  Replaced wrapper with from-scratch per-instance core.
// 2026-12-02  TC  Dispatch table built at runtime; generated cpu_m68000_ops.inc removed.
// 2026-12-02  TC  Trace exception (vector 9).
// 2026-12-02  TC  Address-error exception (vector 3).
// 2026-12-02  TC  Fault diagnostics logging (address error, halt, trace).
// -----------------------------------------------------------------------------

#ifndef _CPU_M68000_H_
#define _CPU_M68000_H_

#pragma once

#include <cstdint>
#include <climits>
#include "deftypes.h"   // MemoryReadByte / MemoryWriteByte / MemoryReadWord / MemoryWriteWord

// IRQ-ack callback sentinel: return this from a set_irq_ack_callback handler to
// tell the CPU to use the auto-vector for the IRQ level instead of a driver-
// supplied vector number. Mirrors Musashi's M68K_INT_ACK_AUTOVECTOR so existing
// call sites (e.g. aztarac) keep working.
#define CPU_M68000_INT_ACK_AUTOVECTOR ((int)0xffffffff)

class cpu_m68000;

// Opcode handler signature. The dispatch table s_optable (built at startup by
// build_optable()) is an array of these; each handler receives the live instance.
typedef void (*cpuop_func)(cpu_m68000*);

class cpu_m68000 {
public:
    // ---- Construction / lifecycle ---------------------------------------
    // 8-bit + 16-bit AAE handler tables plus the CPU slot. Stores the handler
    // pointers and pulses reset (which fetches SP from $000000 and PC from
    // $000004 through the supplied tables, so the memory map must be live before
    // construction). Unlike the old wrapper, creating multiple instances is fine.
    cpu_m68000(MemoryReadByte*  read8,  MemoryWriteByte* write8,
               MemoryReadWord*  read16, MemoryWriteWord* write16,
               int cpu_num);
    ~cpu_m68000();

    // ---- Main entry points (mirror cpu_m6809) ---------------------------
    void reset();              // 68000 RESET: SP from $000000, PC from $000004, S=1, I=7
    int  exec(int cycles);     // run ~cycles worth of instructions; returns cycles actually run
    int  get_ticks(int reset); // running, resettable elapsed-cycle count (real, unlike Musashi)
    void end_timeslice();      // same as request_yield() (kept for API compatibility)
    // Cooperative yield: exec() stops after the instruction in progress and returns the
    // cycles actually run. The flag is cleared at the top of every exec().
    void request_yield() { m_yield_requested = true; }

    // Cycles consumed so far within the CURRENT exec() slice (slice budget minus
    // what remains). odometer / the AAE timer clock only advance at slice
    // boundaries; this exposes the per-instruction progress *inside* a slice so a
    // slice-granular clock (e.g. the PIT) can read an accurate mid-slice value.
    // Reads 0 between slices and during the end-of-slice timer_update (the base
    // has already absorbed the slice by then), so callers never double-count.
    int  cycles_run_this_slice() const { return m_slice_cycles - cycles_left; }

    // ---- Interrupt input ------------------------------------------------
    // 68000 IPL pins encode level 0..7. Level 0 = no interrupt; 1..6 are masked
    // by the SR interrupt level; level 7 is the NMI-like, always-serviced input.
    // The level latches until serviced (autovector path) or cleared via level 0.
    void irq_line(int level);

    // ---- Interrupt-acknowledge hook -------------------------------------
    // Optional callback invoked during IACK to read the vector number. Return a
    // vector 0x02..0xFF, or CPU_M68000_INT_ACK_AUTOVECTOR to take the autovector
    // (0x18 + level). Used by aztarac (returns 0xc).
    void set_irq_ack_callback(int (*cb)(int)) { m_int_ack_cb = cb; }

    // ---- RESET instruction hook -----------------------------------------
    // Called (with this CPU's number) when the CPU executes the RESET instruction in
    // supervisor mode. On real hardware RESET pulses the RESET line to the board's other
    // devices for 124 clocks; the CPU itself is NOT reset. Drivers hook it to reset
    // their peripherals. Timing is unchanged (132 cycles).
    void set_reset_instr_callback(void (*cb)(int cpu_num)) { m_reset_instr_cb = cb; }
    void note_reset_instr();    // internal: run by the RESET handler (logs once, calls the hook)

    // ---- Address-error mode ---------------------------------------------
    // What an odd word/long access (or a jump / vector to an odd address) does. Consulted only
    // once an access is already known to be odd, so the normal path does not pay for it.
    //   Off    - the access happens, misaligned, as in the core before address errors; no log.
    //   Warn   - (default) the access happens as in Off, and it is logged: the first one of each
    //            core at LOG_INFO, later ones counted (address_error_count()) and logged at
    //            LOG_DEBUG. No exception, no halt.
    //   Strict - the real 68000: address-error exception (vector 3), double fault halts the CPU,
    //            logged as described under LOGGING.
    // AAE applies the aae.ini setting m68000_address_errors (off | warn | strict) when it
    // constructs the cores; a driver that calls this afterwards overrides it.
    enum class AddressErrorMode { Off, Warn, Strict };
    void set_address_error_mode(AddressErrorMode m) { m_ae_mode = m; }
    AddressErrorMode address_error_mode() const { return m_ae_mode; }
    bool address_errors_strict() const { return m_ae_mode == AddressErrorMode::Strict; }

    // ---- Debug surface --------------------------------------------------
    uint32_t GetPC()     const { return pc; }
    uint32_t GetPPC()    const { return ppc; }        // start address of the current instruction
    uint32_t GetSP()     const { return dar[15]; }   // active stack pointer (A7)
    uint16_t GetSR()     const;                       // packed status register
    int      GetCpuNum() const { return m_cpu_num; }

    // ---- Fault diagnostics (counted on the fault paths only) ------------
    uint32_t address_error_count() const { return m_ae_count; }    // Strict: address errors taken; Warn: odd accesses seen; Off: 0
    uint32_t halt_count()          const { return m_halt_count; }  // transitions into the halted state
    uint32_t trace_count()         const { return m_trace_count; } // trace exceptions taken

    // ---- Legacy AAE / Musashi-style API ---------------------------------
    // Thin name-compat wrappers so older call sites keep working unchanged.
    void reset68k()                 { reset(); }
    int  exec68k(int c)             { return exec(c); }
    int  get68kticks(int r)         { return get_ticks(r); }
    void cause_interrupt(int level) { irq_line(level); }
    void clear_pending_interrupts() { irq_line(0); }

    // ---- Architectural register / flag state ----------------------------
    // Public because the generated opcode handlers (free functions in the .cpp)
    // operate on it directly. Treat as read-only from driver code except via the
    // accessors above; the test harness also seeds these.
    uint32_t dar[16];     // data/address file: dar[0..7]=D0..D7, dar[8..15]=A0..A7 (dar[15]=active SP)
    uint32_t sp_other;    // the inactive stack pointer (USP while supervisor, SSP while user)
    uint32_t pc, ppc;     // program counter, and previous PC (instruction start; for exceptions/debug)
    uint16_t ir;          // current instruction word (opcode being executed)
    uint8_t  flag_n, flag_z, flag_v, flag_c, flag_x;  // condition flags, each 0 or 1
    uint8_t  int_mask;    // SR interrupt mask, bits I2..I0 (0..7)
    bool     s_flag;      // supervisor mode
    bool     t_flag;      // trace mode (SR bit 15)
    bool     trace_pending; // the instruction just run started with T set: take the trace exception at the next boundary
    bool     stopped;     // halted by the STOP instruction until an eligible interrupt
    bool     halted;      // hard-halted (double address error, odd reset vector)
    int      cycles_left; // remaining budget within the current exec() slice
    uint64_t odometer;    // total cycles executed since construction (drives get_ticks)
    uint8_t  irq_pending; // latched IPL level 0..7 (0 = none)
    // Internal, not part of the driver API: written only by the MOVE handler (a free function, hence
    // public) when its destination write takes an address error; read by resolve_data_fault().
    uint32_t ae_move_value = 0;

    // ---- Memory access --------------------------------------------------
    // Public so the generated handlers can call them. Each walks the appropriate
    // AAE handler table; addresses are masked to 24 bits. read32/write32 are
    // composed from two 16-bit accesses (high word first), matching the 16-bit bus.
    // Word and long accesses at an odd address raise the address error (they throw
    // address_fault, caught in exec()); byte accesses never fault.
    uint32_t read8 (uint32_t a);
    uint32_t read16(uint32_t a);
    uint32_t read32(uint32_t a);
    void     write8 (uint32_t a, uint32_t v);
    void     write16(uint32_t a, uint32_t v);
    void     write32(uint32_t a, uint32_t v);
    // Instruction-stream fetches (advance PC). Used by the decode loop and EA engine.
    // PC is kept even (every jump checks its target), so fetches skip the alignment check.
    uint32_t fetch16() { uint32_t v = read16_bus(pc); pc += 2; return v; }
    uint32_t fetch32() { uint32_t v = fetch16() << 16; return v | fetch16(); }

    // ---- Address error (group 0) ----------------------------------------
    struct address_fault {};       // thrown by an odd word/long access; caught in exec()
    // Odd data access. Strict: records the access and throws. Off / Warn: returns (after the Warn
    // log) and the caller performs the access misaligned. 'write' is the R/W direction, 'is_long' the size.
    void data_address_error(uint32_t addr, bool write, bool is_long);
    // Jump / return / vector to an odd address: the prefetch at the target faults (Strict; Off / Warn
    // return and execution continues at the odd PC). The chip stacks a PC that depends on the
    // instruction (SingleStepTests data), given here. 'pre' is the clocks the instruction spent
    // before that prefetch.
    void fetch_address_error(uint32_t target, int pre, uint32_t stacked_pc, int start = INT_MIN);  // start: INT_MIN = the current instruction
    void check_jump(int pre, uint32_t stacked_pc) { if (pc & 1) fetch_address_error(pc, pre, stacked_pc); }

    // ---- Status register / condition codes ------------------------------
    void     set_sr(uint16_t sr);  // load full SR (mode bits + CCR); swaps the active SP if S changes
    void     set_ccr(uint8_t ccr); // load just the condition codes (low byte: X N Z V C)
    uint16_t make_sr() const;      // pack the split flags + mode bits into the 16-bit SR

    // ---- Exceptions / interrupts ----------------------------------------
    // Build the exception frame, enter supervisor, vector via the table; charges 'cycles' (the
    // exception's total time). Public only for the opcode handlers (free functions): call it only
    // from inside exec(), never from driver code.
    void take_exception(int vector, int cycles);

    // ---- Effective-address engine ---------------------------------------
    // mode/reg are the 3-bit fields from the opcode; size is 0=byte, 1=word, 2=long.
    // ea_addr advances PC over any extension words and returns the computed address
    // (0 for register-direct / immediate modes, which have no address). ea_read/
    // ea_write handle all modes including register-direct and immediate. Read-
    // modify-write callers must compute the address once via ea_addr, then use
    // ea_read_addr + a sized write, to avoid advancing PC/registers twice.
    uint32_t ea_addr(int mode, int reg, int size);                       // compute EA, advancing PC
    uint32_t ea_read(int mode, int reg, int size);                       // operand value (zero-extended)
    void     ea_write(int mode, int reg, int size, uint32_t v);          // store to the operand
    uint32_t ea_read_addr(int mode, int reg, int size, uint32_t addr);   // value at a precomputed address

private:
    uint32_t read16_bus(uint32_t a);   // word read through the handler table, no alignment check
    uint32_t read16_odd(uint32_t a);   // odd-address slow paths of read16 / write16 / read32 / write32
    void     write16_odd(uint32_t a, uint32_t v);
    uint32_t read32_odd(uint32_t a);
    void     write32_odd(uint32_t a, uint32_t v);
    int  service_events();             // slow path at a boundary: trace / interrupt / T / stop / halt (see exec())
    void check_interrupts();           // service a pending IRQ if its level outranks the mask (or is 7)
    void take_trace();                 // trace exception (vector 9) for the instruction that just completed
    void enter_halt(const char* why);  // halt (double fault etc.); logs once per halt event

    // ---- Address-error bookkeeping (slow path only) ---------------------
    void push_exception_frame(uint16_t sr, int vector, int cycles);  // shared by exceptions and interrupts
    void address_error_exception();    // build the group-0 frame for the recorded fault (exec()'s catch)
    void resolve_data_fault(int& pre, uint32_t& stacked_pc, uint16_t& stacked_ir, bool& program);
    uint32_t m_ae_addr = 0;            // faulting access address (full 32 bits, as the chip stacks it)
    bool     m_ae_write = false;       // the faulting access was a write
    bool     m_ae_long = false;        // the faulting access was a long (else word)
    bool     m_ae_program = false;     // program space (prefetch at a jump / vector target)
    bool     m_ae_resolved = false;    // pre / stacked PC given by the thrower (else decoded from IR)
    int      m_ae_pre = 0;             // clocks the instruction / exception spent before the faulting access
    uint32_t m_ae_spc = 0;             // PC the frame stacks (resolved faults)
    int      m_ae_start = 0;           // cycles_left at the start of the faulting instruction / exception

    void note_misaligned(uint32_t addr, bool write, bool is_long, bool fetch);  // Warn mode: count + log
    AddressErrorMode m_ae_mode = AddressErrorMode::Warn;

    // ---- Fault diagnostics (see address_error_count() etc.) -------------
    uint32_t m_ae_count = 0;           // address errors taken / misaligned accesses warned; the first one is logged at Info
    uint32_t m_halt_count = 0;         // halt events (each logged at Info)
    uint32_t m_trace_count = 0;        // trace exceptions taken; the first one is logged at Info

    // ---- Caller-supplied AAE memory handler tables ----------------------
    MemoryReadByte*  m_read8   = nullptr;
    MemoryWriteByte* m_write8  = nullptr;
    MemoryReadWord*  m_read16  = nullptr;
    MemoryWriteWord* m_write16 = nullptr;

    int  m_cpu_num   = 0;          // CPU slot index (for logging / GetCpuNum)
    int  m_tick_base = 0;          // get_ticks() baseline (subtracted from odometer)
    int  m_slice_cycles = 0;       // current exec() slice budget snapshot (for cycles_run_this_slice())
    int  (*m_int_ack_cb)(int) = nullptr;  // optional IACK vector callback
    void (*m_reset_instr_cb)(int) = nullptr;  // optional RESET-instruction hook
    bool m_reset_logged = false;           // RESET logged once per instance
    bool m_yield_requested = false;        // request_yield(): stop exec() after this instruction
};

#endif // _CPU_M68000_H_
