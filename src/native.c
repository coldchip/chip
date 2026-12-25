/*
	chip-native: compiles Chip bytecode to an x86-64 Linux executable.

	Every method becomes one assembly function and every bytecode register
	a 16-byte slot of its frame, the value and then the reference tag: the
	layout the interpreter uses, so both share the runtime and the garbage
	collector (runtime.c).

	    %rbx              frame base + 128, so the first 16 registers are
	                      reachable with one byte displacements
	    16*n - 128(%rbx)  register n

	A call saves %rbx and moves it to the first argument, which becomes
	the callee's register 0, where the callee leaves its result:

	    pushq %rbx; leaq 16*b(%rbx), %rbx; call chip_mN; popq %rbx

	The push keeps %rsp 16-byte aligned inside every method, as calls into
	the C runtime require, so methods need no prologue for alignment.

	Each instruction loads its operands, computes in %rax or %xmm0 and
	stores its result in its register's slot, with one exception: a result
	that only the next instruction reads is handed to it in a machine
	register, as a constant, or as a condition in the flags. So
	"li t, 10; blt i, t, L" becomes "cmpq $10, i; jl L", and a field that
	is loaded to be added is never stored. Liveness analysis finds the
	results that only the next instruction reads.

	Null references, division by zero and stack overflow are not tested by
	the generated code; the resulting hardware faults are turned into Chip
	runtime errors by runtime_native.c. Like a C compiler, chip-native
	trusts that its input was produced by chipc: it does not check types
	again the way the interpreter does.

	The assembly is written in AT&T syntax and handed to cc, which
	assembles it and links it with libchiprt.a.
*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <inttypes.h>
#include <limits.h>
#include <unistd.h>
#include <spawn.h>
#include <sys/wait.h>
#include "chip.h"
#include "bytecode.h"
#include "runtime.h"

extern char **environ;

#define BIAS 128

/* how an instruction reads an operand */
typedef enum {
	USE_INT,      /* its 64-bit value */
	USE_FLOAT,    /* its value as a float */
	USE_SLOT,     /* the whole slot, copied with its tag */
	USE_BRANCH    /* whether it is 0, for beqz and bnez */
} use_t;

/* where the result the previous instruction handed to the current one is */
typedef enum {
	HANDED_NONE,
	HANDED_RAX,     /* the value in %rax, its tag 0 */
	HANDED_XMM0,    /* a float in %xmm0, its tag 0 */
	HANDED_SLOT,    /* the whole slot in %xmm0 */
	HANDED_IMM,     /* a constant, its tag 0 */
	HANDED_FLAGS    /* a comparison in the flags: 1 when 'cc' holds and, if 'ordered', the parity flag is clear */
} place_t;

typedef struct handed_t {
	place_t      place;
	int64_t      reg;
	int64_t      imm;
	const char  *cc;
	bool         ordered;
} handed_t;

static FILE           *out;
static chip_program_t *program;
static bool            debug_names;   /* -g: method names for runtime error messages */
static bool            uses_vtables;  /* the program makes virtual calls */
static bool            uses_casts;    /* the program has checkcasts, which name classes in errors */

/* the method being compiled */
static uint32_t        current;
static chip_method_t  *method;
static chip_code_t     code;
static bool           *targeted;      /* instructions a jump lands on */
static uint64_t       *live;          /* per instruction, the registers live after it */
static size_t          words;         /* 64-bit words in a register set */
static bool           *int_regs;      /* registers whose tag is always 0, see find_int_registers() */
static bool            uses_bounds;   /* needs the bounds failure stub */
static bool            uses_null;     /* needs the null failure stub */
static uint32_t       *cast_sites;    /* class of each checkcast in the method, for its failure stub */
static uint32_t        ncast_sites;
static uint32_t        nswitches;

static handed_t        given;         /* what the previous instruction handed to the current one */
static handed_t        handing;       /* what the current one hands to the next */
static int             next_use;      /* how the next instruction reads the current one's result, -1 if it is stored */

static void emit(const char *format, ...) __attribute__((format(printf, 1, 2)));

static void emit(const char *format, ...) {
	va_list args;
	fputc('\t', out);
	va_start(args, format);
	vfprintf(out, format, args);
	va_end(args);
	fputc('\n', out);
}

/* operand strings live in rotating buffers, enough for one instruction */
static const char *text(const char *format, ...) __attribute__((format(printf, 1, 2)));

static const char *text(const char *format, ...) {
	static char buffers[8][64];
	static int  next;
	char       *buffer = buffers[next++ & 7];
	va_list     args;
	va_start(args, format);
	vsnprintf(buffer, sizeof(buffers[0]), format, args);
	va_end(args);
	return buffer;
}

static int64_t offset_of(int64_t r) {
	return r * RT_SLOT_SIZE - BIAS;
}

/* the value and the tag of register r */
static const char *value_of(int64_t r) {
	return offset_of(r) ? text("%" PRId64 "(%%rbx)", offset_of(r)) : "(%rbx)";
}

static const char *tag_of(int64_t r) {
	return text("%" PRId64 "(%%rbx)", offset_of(r) + RT_SLOT_TAG);
}

static const char *label_of(int32_t insn) {
	return text(".L%u_%d", current, insn);
}

static bool fits32(int64_t value) {
	return value >= INT32_MIN && value <= INT32_MAX;
}

/* the shortest way to put a constant in a register */
static void load_imm(int64_t value, const char *reg64, const char *reg32) {
	if(value == 0) {
		emit("xorl %s, %s", reg32, reg32);
	} else if(value > 0 && value <= UINT32_MAX) {
		emit("movl $%" PRId64 ", %s", value, reg32);
	} else if(fits32(value)) {
		emit("movq $%" PRId64 ", %s", value, reg64);
	} else {
		emit("movabsq $%" PRId64 ", %s", value, reg64);
	}
}

/* writes a constant to memory, through %rdx when it needs 64 bits */
static void store_imm(const char *to, int64_t value) {
	if(fits32(value)) {
		emit("movq $%" PRId64 ", %s", value, to);
	} else {
		emit("movabsq $%" PRId64 ", %%rdx", value);
		emit("movq %%rdx, %s", to);
	}
}

/* a register's tag, unless it is always 0 */
static void clear_tag(int64_t r) {
	if(!int_regs[r]) {
		emit("movb $0, %s", tag_of(r));
	}
}

static const char *inverse(const char *cc) {
	static const char *pairs[][2] = {
		{ "e", "ne" }, { "l", "ge" }, { "le", "g" }, { "a", "be" }, { "ae", "b" },
	};
	for(size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++) {
		if(strcmp(cc, pairs[i][0]) == 0) return pairs[i][1];
		if(strcmp(cc, pairs[i][1]) == 0) return pairs[i][0];
	}
	return cc;
}

/* the condition with the operands swapped: x < y is y > x */
static const char *mirror(const char *cc) {
	static const char *pairs[][2] = { { "l", "g" }, { "le", "ge" } };
	for(size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++) {
		if(strcmp(cc, pairs[i][0]) == 0) return pairs[i][1];
		if(strcmp(cc, pairs[i][1]) == 0) return pairs[i][0];
	}
	return cc;
}

/*
	analysis
*/

static bool in_set(const uint64_t *set, int64_t r) {
	return (set[r / 64] >> (r % 64)) & 1;
}

static void put_in_set(uint64_t *set, int64_t r, bool value) {
	set[r / 64] = (set[r / 64] & ~((uint64_t)1 << (r % 64))) | ((uint64_t)value << (r % 64));
}

static bool is_live_after(uint32_t i, int64_t r) {
	return in_set(live + words * i, r);
}

/*
	live[i]: the registers that some path after instruction i reads
	before writing them. Computed backwards until nothing changes.
*/
static void find_live_registers(void) {
	uint64_t *before = xcalloc(words * (code.count + 1), sizeof(uint64_t));
	uint64_t *in     = xmalloc(sizeof(uint64_t) * words);

	live = xrealloc(live, sizeof(uint64_t) * words * (code.count + 1));
	memset(live, 0, sizeof(uint64_t) * words * (code.count + 1));

	for(bool changed = true; changed; ) {
		changed = false;
		for(uint32_t i = code.count; i-- > 0; ) {
			chip_insn_t      *insn  = &code.insns[i];
			uint64_t         *after = live + words * i;
			chip_registers_t  use;

			/* after an instruction: what its successors need */
			bool falls_through = insn->op != OP_J && insn->op != OP_RET && insn->op != OP_SWITCH && i + 1 < code.count;
			for(uint32_t s = 0; s < 2 + insn->ntable; s++) {
				int64_t next = s == 0 ? (falls_through ? (int64_t)i + 1 : -1) : s == 1 ? insn->target : insn->table[s - 2];
				for(size_t w = 0; next >= 0 && w < words; w++) {
					after[w] |= before[words * next + w];
				}
			}

			/* before it: less what it writes, plus what it reads */
			memcpy(in, after, sizeof(uint64_t) * words);
			chip_insn_registers(program, insn, &use);
			for(int64_t r = use.clobbered; r >= 0 && r < method->nregs; r++) {
				put_in_set(in, r, false);
			}
			for(int n = 0; n < use.nwrites; n++) {
				put_in_set(in, use.writes[n], false);
			}
			for(int64_t r = use.object; r < use.object + use.nobject; r++) {
				put_in_set(in, r, false);
			}
			for(int n = 0; n < use.nreads; n++) {
				put_in_set(in, use.reads[n], true);
			}
			for(int64_t r = use.args; r < use.args + use.nargs; r++) {
				put_in_set(in, r, true);
			}
			if(memcmp(in, before + words * i, sizeof(uint64_t) * words) != 0) {
				memcpy(before + words * i, in, sizeof(uint64_t) * words);
				changed = true;
			}
		}
	}

	free(before);
	free(in);
}

/* whether the result of an instruction can be a reference */
static bool writes_reference(const chip_insn_t *insn) {
	switch(insn->op) {
		case OP_MV:
			return !int_regs[insn->arg[1]];
		case OP_LDSTR:
		case OP_NEW:
		case OP_NEWLOCAL:
		case OP_NEWARRAY:
		case OP_GETFIELD:
		case OP_GETSTATIC:
		case OP_ALOAD:
		case OP_CALL:
		case OP_CALLVIRT:
		case OP_SYSCALL:
			return true;
		default:
			return false;
	}
}

/*
	int_regs[r]: register r never holds a reference, so the prologue clears
	its tag and storing to it leaves the tag alone. Parameters come from
	the caller, and calls overwrite the registers from their first
	argument on. Returns whether the frame can hold references at all.
*/
static bool find_int_registers(void) {
	int64_t first_call = method->nregs;
	for(uint32_t i = 0; i < code.count; i++) {
		chip_insn_t *insn = &code.insns[i];
		if((insn->op == OP_CALL || insn->op == OP_CALLVIRT) && insn->arg[0] < first_call) {
			first_call = insn->arg[0];
		}
	}

	int_regs = xrealloc(int_regs, sizeof(bool) * (method->nregs + 1));
	for(uint32_t r = 0; r < method->nregs; r++) {
		int_regs[r] = r >= method->nparams && r < first_call;
	}

	bool references = false;
	for(bool changed = true; changed; ) {
		changed = false;
		for(uint32_t i = 0; i < code.count; i++) {
			chip_registers_t use;
			chip_insn_registers(program, &code.insns[i], &use);
			bool reference = writes_reference(&code.insns[i]);
			for(int n = 0; n < use.nwrites; n++) {
				if(reference && int_regs[use.writes[n]]) {
					int_regs[use.writes[n]] = false;
					changed = true;
				}
				references = references || reference;
			}
			for(int64_t r = use.object; r < use.object + use.nobject; r++) {
				int_regs[r] = false;
				references = true;
			}
		}
	}
	return references;
}

static use_t operand_use(const chip_insn_t *insn, int n) {
	switch(insn->op) {
		case OP_MV:
		case OP_RET:
		case OP_PUTSTATIC:
			return USE_SLOT;
		case OP_PUTFIELD:
		case OP_ASTORE:
			return n == 0 ? USE_SLOT : USE_INT;
		case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: case OP_FREM:
		case OP_FNEG: case OP_FEQ: case OP_FLT: case OP_FLE: case OP_F2I:
			return USE_FLOAT;
		case OP_BEQZ:
		case OP_BNEZ:
			return USE_BRANCH;
		default:
			return USE_INT;
	}
}

/* instructions whose result can stay in a machine register, those that do not write it through the runtime */
static bool computes_result(opcode_t op) {
	switch(op) {
		case OP_LI:
		case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_REM:
		case OP_AND: case OP_OR: case OP_XOR: case OP_SLL: case OP_SRA:
		case OP_ADDI: case OP_ANDI: case OP_ORI: case OP_XORI: case OP_SLLI: case OP_SRAI:
		case OP_NEG: case OP_SEQ: case OP_SNE: case OP_SLT: case OP_SLE:
		case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: case OP_FREM:
		case OP_FNEG: case OP_FEQ: case OP_FLT: case OP_FLE: case OP_I2F: case OP_F2I:
		case OP_GETFIELD: case OP_GETSTATIC: case OP_ALOAD: case OP_BALOAD: case OP_ALEN: case OP_INSTANCEOF:
			return true;
		default:
			return false;
	}
}

/*
	The result of instruction i is handed to instruction i + 1 when only
	that one reads it, as exactly one of its operands, and nothing jumps
	between them. Returns how it reads it, or -1 if the result is stored.
*/
static int hand_over(uint32_t i) {
	chip_insn_t *insn = &code.insns[i];
	if(!computes_result(insn->op) || i + 1 >= code.count || targeted[i + 1]) {
		return -1;
	}

	int64_t      d      = insn->arg[0];
	chip_insn_t *next   = &code.insns[i + 1];
	const char  *format = chip_opcodes[next->op].format;
	int          reads  = 0;
	int          read   = -1;
	bool         writes = false;

	for(int n = 0; format[n] && format[n] != 't'; n++) {
		if(format[n] == 'r' && next->arg[n] == d) {
			reads++;
			read = n;
		}
		writes = writes || (format[n] == 'd' && next->arg[n] == d);
	}
	if(reads != 1 || (!writes && is_live_after(i + 1, d))) {
		return -1;
	}
	return (int)operand_use(next, read);
}

/*
	operands: the register's slot, or what the previous instruction handed over
*/

static bool is_given(int64_t r) {
	return given.place != HANDED_NONE && given.reg == r;
}

static bool given_in(int64_t r, place_t place) {
	return is_given(r) && given.place == place;
}

static bool given_in_xmm0(int64_t r) {
	return given_in(r, HANDED_XMM0) || given_in(r, HANDED_SLOT);
}

/* a source operand with r's value: an immediate, a register or memory; other constants go to 'scratch' */
static const char *int_source(int64_t r, const char *scratch) {
	if(given_in(r, HANDED_RAX)) {
		return "%rax";
	}
	if(given_in(r, HANDED_IMM)) {
		if(fits32(given.imm)) {
			return text("$%" PRId64, given.imm);
		}
		emit("movabsq $%" PRId64 ", %s", given.imm, scratch);
		return scratch;
	}
	if(given_in_xmm0(r)) {
		emit("movq %%xmm0, %s", scratch);
		return scratch;
	}
	return value_of(r);
}

/* the same, never an immediate */
static const char *int_place(int64_t r, const char *scratch64, const char *scratch32) {
	if(given_in(r, HANDED_IMM)) {
		load_imm(given.imm, scratch64, scratch32);
		return scratch64;
	}
	return int_source(r, scratch64);
}

static void load_int(int64_t r, const char *reg64, const char *reg32) {
	const char *from = int_place(r, reg64, reg32);
	if(strcmp(from, reg64) != 0) {
		emit("movq %s, %s", from, reg64);
	}
}

/* a float operand: memory or an xmm register; other places go to 'xmm' */
static const char *float_source(int64_t r, const char *xmm) {
	if(given_in_xmm0(r)) {
		return "%xmm0";
	}
	if(given_in(r, HANDED_RAX)) {
		emit("movq %%rax, %s", xmm);
		return xmm;
	}
	if(given_in(r, HANDED_IMM)) {
		load_imm(given.imm, "%rcx", "%ecx");
		emit("movq %%rcx, %s", xmm);
		return xmm;
	}
	return value_of(r);
}

static void load_float(int64_t r, const char *xmm) {
	const char *from = float_source(r, xmm);
	if(strcmp(from, xmm) != 0) {
		emit(from[0] == '%' ? "movapd %s, %s" : "movsd %s, %s", from, xmm);
	}
}

/* copies register r, value and tag, to memory; tag NULL leaves the tag alone */
static void copy_to(int64_t r, const char *value, const char *tag) {
	if(given_in(r, HANDED_SLOT)) {
		emit("movups %%xmm0, %s", value);
		return;
	}
	if(is_given(r)) {
		if(given.place == HANDED_XMM0) {
			emit("movsd %%xmm0, %s", value);
		} else if(given.place == HANDED_RAX) {
			emit("movq %%rax, %s", value);
		} else {
			store_imm(value, given.imm);
		}
		if(tag) {
			emit("movb $0, %s", tag);
		}
		return;
	}
	emit("movups %s, %%xmm0", value_of(r));
	emit("movups %%xmm0, %s", value);
}

/* the base register for an access to the object in register r: %rax if it was handed over there, else %rcx */
static const char *object_base(int64_t r) {
	if(given_in(r, HANDED_RAX)) {
		return "%rax";
	}
	load_int(r, "%rcx", "%ecx");
	return "%rcx";
}

/*
	results: stored in register d, or handed to the next instruction the
	way it reads them
*/

static void hand(place_t place, int64_t d, int64_t imm, const char *cc, bool ordered) {
	handing = (handed_t){ place, d, imm, cc, ordered };
}

static void int_result(int64_t d) {
	if(next_use >= 0) {
		hand(HANDED_RAX, d, 0, NULL, false);
		return;
	}
	emit("movq %%rax, %s", value_of(d));
	clear_tag(d);
}

static void float_result(int64_t d) {
	if(next_use >= 0) {
		hand(HANDED_XMM0, d, 0, NULL, false);
		return;
	}
	emit("movsd %%xmm0, %s", value_of(d));
	clear_tag(d);
}

static void imm_result(int64_t d, int64_t imm) {
	if(next_use >= 0) {
		hand(HANDED_IMM, d, imm, NULL, false);
		return;
	}
	store_imm(value_of(d), imm);
	clear_tag(d);
}

/* a slot in memory, a field or an element, becomes register d */
static void slot_result(int64_t d, const char *slot) {
	switch(next_use) {
		case USE_INT:
		case USE_BRANCH:
			emit("movq %s, %%rax", slot);
			hand(HANDED_RAX, d, 0, NULL, false);
		break;
		case USE_FLOAT:
			emit("movsd %s, %%xmm0", slot);
			hand(HANDED_XMM0, d, 0, NULL, false);
		break;
		case USE_SLOT:
			emit("movups %s, %%xmm0", slot);
			hand(HANDED_SLOT, d, 0, NULL, false);
		break;
		default:
			emit("movups %s, %%xmm0", slot);
			emit("movups %%xmm0, %s", value_of(d));
		break;
	}
}

/* a comparison in the flags: a branch takes it as it is, anything else gets 1 or 0 */
static void compare_result(int64_t d, const char *cc, bool ordered) {
	if(next_use == USE_BRANCH) {
		hand(HANDED_FLAGS, d, 0, cc, ordered);
		return;
	}
	emit("set%s %%al", cc);
	if(ordered) {
		emit("setnp %%cl");
		emit("andb %%cl, %%al");
	}
	emit("movzbl %%al, %%eax");
	int_result(d);
}

/*
	instructions
*/

/* compares registers x and y and returns the condition for "x cc y" */
static const char *int_compare(int64_t x, int64_t y, const char *cc) {
	if(given_in(y, HANDED_IMM) && fits32(given.imm)) {
		emit("cmpq $%" PRId64 ", %s", given.imm, value_of(x));
		return cc;
	}
	if(given_in(x, HANDED_IMM) && fits32(given.imm)) {
		emit("cmpq $%" PRId64 ", %s", given.imm, value_of(y));
		return mirror(cc);
	}
	if(is_given(y)) {
		emit("cmpq %s, %s", int_place(y, "%rcx", "%ecx"), value_of(x));
		return cc;
	}
	load_int(x, "%rax", "%eax");
	emit("cmpq %s, %%rax", int_source(y, "%rcx"));
	return cc;
}

static const char *int_condition(opcode_t op) {
	switch(op) {
		case OP_SEQ: case OP_BEQ: return "e";
		case OP_SNE: case OP_BNE: return "ne";
		case OP_SLT: case OP_BLT: return "l";
		case OP_BGE:              return "ge";
		default:                  return "le";
	}
}

static void int_binary(opcode_t op, int64_t d, int64_t x, int64_t y) {
	const char *name = op == OP_ADD ? "addq" : op == OP_SUB ? "subq" : op == OP_AND ? "andq" :
	                   op == OP_OR ? "orq" : op == OP_XOR ? "xorq" : "imulq";

	if(op == OP_MUL && given_in(y, HANDED_IMM) && fits32(given.imm)) {
		emit("imulq $%" PRId64 ", %s, %%rax", given.imm, value_of(x));
	} else if(op == OP_MUL && given_in(x, HANDED_IMM) && fits32(given.imm)) {
		emit("imulq $%" PRId64 ", %s, %%rax", given.imm, value_of(y));
	} else if(given_in(y, HANDED_RAX) && op == OP_SUB) {
		/* x - y is -y + x */
		emit("negq %%rax");
		emit("addq %s, %%rax", value_of(x));
	} else if(given_in(y, HANDED_RAX)) {
		emit("%s %s, %%rax", name, value_of(x));
	} else {
		load_int(x, "%rax", "%eax");
		emit("%s %s, %%rax", name, int_source(y, "%rcx"));
	}
	int_result(d);
}

/* "addq $n, %rax" and the like, on a register or memory */
static void immediate_operation(opcode_t op, int64_t imm, const char *to) {
	switch(op) {
		case OP_ADDI: emit("addq $%" PRId64 ", %s", imm, to); break;
		case OP_ANDI: emit("andq $%" PRId64 ", %s", imm, to); break;
		case OP_ORI:  emit("orq $%" PRId64 ", %s", imm, to); break;
		case OP_SLLI: emit("salq $%" PRId64 ", %s", imm, to); break;
		case OP_SRAI: emit("sarq $%" PRId64 ", %s", imm, to); break;
		default:
			if(imm == -1) {
				emit("notq %s", to);
			} else {
				emit("xorq $%" PRId64 ", %s", imm, to);
			}
		break;
	}
}

static void int_immediate(opcode_t op, int64_t d, int64_t x, int64_t imm) {
	if(op == OP_SLLI || op == OP_SRAI) {
		imm &= 63;
	}
	/* addi 0 turns a reference into its address, and ori and xori 0 copy */
	bool nothing = (op == OP_ADDI || op == OP_ORI || op == OP_XORI) && imm == 0;

	if(!fits32(imm)) {
		load_int(x, "%rax", "%eax");
		emit("movabsq $%" PRId64 ", %%rcx", imm);
		emit("%s %%rcx, %%rax", op == OP_ADDI ? "addq" : op == OP_ANDI ? "andq" : op == OP_ORI ? "orq" : "xorq");
		int_result(d);
		return;
	}
	/* x++: the register changes in place */
	if(d == x && next_use < 0 && !is_given(x)) {
		if(!nothing) {
			immediate_operation(op, imm, value_of(d));
		}
		clear_tag(d);
		return;
	}
	load_int(x, "%rax", "%eax");
	if(op == OP_ANDI && imm == 255) {
		emit("movzbl %%al, %%eax");
	} else if(!nothing) {
		immediate_operation(op, imm, "%rax");
	}
	int_result(d);
}

static void int_shift(opcode_t op, int64_t d, int64_t x, int64_t y) {
	/* the count goes to %cl, the CPU masks it to 6 bits like the language */
	if(given_in(y, HANDED_RAX)) {
		emit("movq %%rax, %%rcx");
	} else {
		load_int(y, "%rcx", "%ecx");
	}
	load_int(x, "%rax", "%eax");
	emit("%s %%cl, %%rax", op == OP_SLL ? "salq" : "sarq");
	int_result(d);
}

static void int_divide(opcode_t op, int64_t d, int64_t x, int64_t y) {
	/* always idivq %rcx: runtime_native.c recognizes it when INT64_MIN / -1 traps */
	if(given_in(y, HANDED_RAX)) {
		emit("movq %%rax, %%rcx");
	} else {
		load_int(y, "%rcx", "%ecx");
	}
	load_int(x, "%rax", "%eax");
	emit("cqto");
	emit("idivq %%rcx");
	if(op == OP_REM) {
		emit("movq %%rdx, %%rax");
	}
	int_result(d);
}

static void float_binary(opcode_t op, int64_t d, int64_t x, int64_t y) {
	const char *name = op == OP_FADD ? "addsd" : op == OP_FSUB ? "subsd" : op == OP_FMUL ? "mulsd" : "divsd";

	if(op == OP_FREM) {
		if(given_in_xmm0(y)) {
			emit("movapd %%xmm0, %%xmm1");
			load_float(x, "%xmm0");
		} else {
			load_float(x, "%xmm0");
			load_float(y, "%xmm1");
		}
		emit("call chip_rt_fmod");
	} else if(given_in_xmm0(y) && (op == OP_FADD || op == OP_FMUL)) {
		emit("%s %s, %%xmm0", name, float_source(x, "%xmm1"));
	} else if(given_in_xmm0(y)) {
		emit("movapd %%xmm0, %%xmm1");
		load_float(x, "%xmm0");
		emit("%s %%xmm1, %%xmm0", name);
	} else {
		load_float(x, "%xmm0");
		emit("%s %s, %%xmm0", name, float_source(y, "%xmm1"));
	}
	float_result(d);
}

/*
	ucomisd sets the flags like an unsigned compare, and also the parity
	flag when either side is NaN. x < y is tested as y > x, which is
	false for NaN without a parity test; x == y does need it.
*/
static void float_compare(opcode_t op, int64_t d, int64_t x, int64_t y) {
	if(op == OP_FEQ) {
		if(given_in_xmm0(y)) {
			emit("ucomisd %s, %%xmm0", float_source(x, "%xmm1"));
		} else {
			load_float(x, "%xmm0");
			emit("ucomisd %s, %%xmm0", float_source(y, "%xmm1"));
		}
		compare_result(d, "e", true);
		return;
	}

	if(given_in_xmm0(x)) {
		load_float(y, "%xmm1");
		emit("ucomisd %%xmm0, %%xmm1");
	} else {
		load_float(y, "%xmm0");
		emit("ucomisd %s, %%xmm0", float_source(x, "%xmm1"));
	}
	compare_result(d, op == OP_FLT ? "a" : "ae", false);
}

static void branch_if_zero(chip_insn_t *insn) {
	int64_t     r      = insn->arg[0];
	bool        zero   = insn->op == OP_BEQZ;
	const char *target = label_of(insn->target);

	if(given_in(r, HANDED_FLAGS) && !given.ordered) {
		emit("j%s %s", zero ? inverse(given.cc) : given.cc, target);
	} else if(given_in(r, HANDED_FLAGS) && zero) {
		emit("jp %s", target);
		emit("jne %s", target);
	} else if(given_in(r, HANDED_FLAGS)) {
		emit("jp 1f");
		emit("je %s", target);
		fprintf(out, "1:\n");
	} else if(given_in(r, HANDED_IMM)) {
		if((given.imm == 0) == zero) {
			emit("jmp %s", target);
		}
	} else if(is_given(r)) {
		const char *value = int_place(r, "%rax", "%eax");
		emit("testq %s, %s", value, value);
		emit("j%s %s", zero ? "e" : "ne", target);
	} else {
		emit("cmpq $0, %s", value_of(r));
		emit("j%s %s", zero ? "e" : "ne", target);
	}
}

/* field offsets beyond the unmapped first page need an explicit null test */
static void null_check_if_far(const char *base, int64_t offset) {
	if(offset + RT_SLOT_SIZE > 4096) {
		emit("testq %s, %s", base, base);
		emit("jz .Lnull%u", current);
		uses_null = true;
	}
}

/* %rax = the array, %rcx = the index, after the bounds check */
static void array_operands(int64_t array, int64_t index) {
	if(given_in(index, HANDED_RAX)) {
		emit("movq %%rax, %%rcx");
	} else {
		load_int(index, "%rcx", "%ecx");
	}
	load_int(array, "%rax", "%eax");
	emit("cmpq %d(%%rax), %%rcx", RT_OBJ_COUNT);
	emit("jae .Lbounds%u", current);
	uses_bounds = true;
}

/* the element of the array in %rax at the byte offset in %rcx, plus 'extra' bytes */
static const char *element(int64_t extra) {
	return text("%" PRId64 "(%%rax,%%rcx)", RT_OBJ_DATA + extra);
}

/* a constant index becomes part of the displacement */
static bool constant_index(int64_t index) {
	return given_in(index, HANDED_IMM) && given.imm >= 0 && given.imm < (1 << 26);
}

static void call(int64_t base, const char *target) {
	emit("pushq %%rbx");
	if(base != 0) {
		emit("leaq %" PRId64 "(%%rbx), %%rbx", base * RT_SLOT_SIZE);
	}
	emit("call %s", target);
	emit("popq %%rbx");
}

/* an object kept in the frame: its header in registers o and o + 1, then its fields */
static void new_local(int64_t d, int64_t class, int64_t o) {
	uint32_t nfields = program->classes[class].nfields;
	emit("xorps %%xmm0, %%xmm0");
	emit("movups %%xmm0, %s", value_of(o));
	emit("movq $%u, %s", nfields, value_of(o + 1));
	emit("movl $0, %" PRId64 "(%%rbx)", offset_of(o + 1) + 8);
	emit("movl $%" PRId64 ", %" PRId64 "(%%rbx)", class, offset_of(o + 1) + 12);
	for(uint32_t f = 0; f < nfields; f++) {
		emit("movups %%xmm0, %s", value_of(o + CHIP_LOCAL_HEADER + f));
	}
	emit("leaq %" PRId64 "(%%rbx), %%rax", offset_of(o) + 8);
	emit("movq %%rax, %s", value_of(d));
	emit("movb $1, %s", tag_of(d));
}

static void compile_insn(chip_insn_t *insn) {
	opcode_t op = insn->op;
	int64_t  a  = insn->arg[0];
	int64_t  b  = insn->arg[1];
	int64_t  c  = insn->arg[2];

	switch(op) {
		case OP_LI:
			imm_result(a, b);
		break;
		case OP_MV:
			if(a != b || is_given(b)) {
				copy_to(b, value_of(a), int_regs[a] ? NULL : tag_of(a));
			}
		break;
		case OP_LDSTR:
			emit("movl $.Lstr%" PRId64 ", %%edi", b);
			emit("leaq %s, %%rsi", value_of(a));
			emit("call chip_rt_ldc");
		break;

		case OP_ADD: case OP_SUB: case OP_MUL:
		case OP_AND: case OP_OR:  case OP_XOR:
			int_binary(op, a, b, c);
		break;
		case OP_DIV: case OP_REM:
			int_divide(op, a, b, c);
		break;
		case OP_SLL: case OP_SRA:
			int_shift(op, a, b, c);
		break;
		case OP_ADDI: case OP_ANDI: case OP_ORI:
		case OP_XORI: case OP_SLLI: case OP_SRAI:
			int_immediate(op, a, b, c);
		break;
		case OP_NEG:
			if(a == b && next_use < 0 && !is_given(b)) {
				emit("negq %s", value_of(a));
				clear_tag(a);
				break;
			}
			load_int(b, "%rax", "%eax");
			emit("negq %%rax");
			int_result(a);
		break;
		case OP_SEQ: case OP_SNE: case OP_SLT: case OP_SLE:
			compare_result(a, int_compare(b, c, int_condition(op)), false);
		break;

		case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: case OP_FREM:
			float_binary(op, a, b, c);
		break;
		case OP_FNEG:
			load_int(b, "%rax", "%eax");
			emit("btcq $63, %%rax");
			int_result(a);
		break;
		case OP_FEQ: case OP_FLT: case OP_FLE:
			float_compare(op, a, b, c);
		break;
		case OP_I2F:
			emit("cvtsi2sdq %s, %%xmm0", int_place(b, "%rax", "%eax"));
			float_result(a);
		break;
		case OP_F2I:
			emit("cvttsd2siq %s, %%rax", float_source(b, "%xmm1"));
			int_result(a);
		break;

		case OP_J:
			emit("jmp %s", label_of(insn->target));
		break;
		case OP_BEQ: case OP_BNE: case OP_BLT: case OP_BGE:
			emit("j%s %s", int_compare(a, b, int_condition(op)), label_of(insn->target));
		break;
		case OP_BEQZ: case OP_BNEZ:
			branch_if_zero(insn);
		break;
		case OP_SWITCH: {
			/* targets past the table and negative ones take the default */
			load_int(a, "%rax", "%eax");
			emit("cmpq $%u, %%rax", insn->ntable - 1);
			emit("jae %s", label_of(insn->table[0]));
			emit("movl .Lswitch%u_%u(,%%rax,4), %%eax", current, nswitches);
			emit("jmp *%%rax");
			fprintf(out, "\t.pushsection .rodata\n\t.p2align 2\n.Lswitch%u_%u:\n", current, nswitches++);
			for(uint32_t t = 1; t < insn->ntable; t++) {
				emit(".long %s", label_of(insn->table[t]));
			}
			fprintf(out, "\t.popsection\n");
		}
		break;
		case OP_CALL:
			call(a, text("chip_m%" PRId64, b));
		break;
		case OP_CALLVIRT: {
			/* the vtable of the object's class; a null object faults reading its class */
			emit("movq %s, %%rax", value_of(a));
			emit("movl %d(%%rax), %%eax", RT_OBJ_CLASS);
			emit("movq .Lvtables(,%%rax,8), %%rax");
			call(a, text("*%u(%%rax)", program->methods[b].vslot * 8));
			uses_vtables = true;
		}
		break;
		case OP_SYSCALL:
			emit("leaq %s, %%rdi", value_of(a));
			switch(b) {
#define DEFINE_SYSCALL(number, name, argc, function) case number: emit("call chip_sys_" #function); break;
				CHIP_SYSCALLS
#undef DEFINE_SYSCALL
			}
		break;
		case OP_RET:
			if(a != 0 || is_given(a)) {
				copy_to(a, value_of(0), tag_of(0));
			}
			emit("ret");
		break;

		case OP_NEW:
			load_imm(program->classes[b].nfields, "%rdi", "%edi");
			load_imm(b, "%rsi", "%esi");
			emit("leaq %s, %%rdx", value_of(a));
			emit("call chip_rt_new");
		break;
		case OP_NEWLOCAL:
			new_local(a, b, c);
		break;
		/*
			Field and array accesses go through the pointer without a null
			test: null faults in the unmapped first page and the fault
			handler reports it. Offsets past that page get an explicit test.
		*/
		case OP_GETFIELD: {
			int64_t     offset = RT_OBJ_DATA + c * RT_SLOT_SIZE;
			const char *base   = object_base(b);
			null_check_if_far(base, offset);
			slot_result(a, text("%" PRId64 "(%s)", offset, base));
		}
		break;
		case OP_PUTFIELD: {
			int64_t     offset = RT_OBJ_DATA + c * RT_SLOT_SIZE;
			const char *base   = object_base(b);
			null_check_if_far(base, offset);
			copy_to(a, text("%" PRId64 "(%s)", offset, base), text("%" PRId64 "(%s)", offset + RT_SLOT_TAG, base));
		}
		break;
		case OP_GETSTATIC:
			slot_result(a, text(".Lstatics+%" PRId64 "(%%rip)", b * RT_SLOT_SIZE));
		break;
		case OP_PUTSTATIC:
			copy_to(a, text(".Lstatics+%" PRId64 "(%%rip)", b * RT_SLOT_SIZE),
			        text(".Lstatics+%" PRId64 "(%%rip)", b * RT_SLOT_SIZE + RT_SLOT_TAG));
		break;
		case OP_NEWARRAY:
			load_int(b, "%rdi", "%edi");
			load_imm(c, "%rsi", "%esi");
			emit("leaq %s, %%rdx", value_of(a));
			emit("call chip_rt_newarray");
		break;
		case OP_ALOAD:
		case OP_BALOAD: {
			bool    constant = constant_index(c);
			int64_t size     = op == OP_BALOAD ? 1 : RT_SLOT_SIZE;
			int64_t offset   = constant ? RT_OBJ_DATA + given.imm * size : 0;
			array_operands(b, c);
			if(!constant && op == OP_ALOAD) {
				emit("shlq $4, %%rcx");
			}
			const char *at = constant ? text("%" PRId64 "(%%rax)", offset) : element(0);
			if(op == OP_BALOAD) {
				emit("movzbl %s, %%eax", at);
				int_result(a);
			} else {
				slot_result(a, at);
			}
		}
		break;
		case OP_ASTORE: {
			/* the value goes to %rdx, unless it is in %xmm0 or a constant, as the array and index take %rax and %rcx */
			if(given_in(a, HANDED_RAX)) {
				emit("movq %%rax, %%rdx");
			}
			array_operands(b, c);
			emit("shlq $4, %%rcx");
			const char *value = element(0);
			const char *tag   = element(RT_SLOT_TAG);
			if(given_in(a, HANDED_SLOT)) {
				emit("movups %%xmm0, %s", value);
			} else if(is_given(a)) {
				if(given.place == HANDED_XMM0) {
					emit("movsd %%xmm0, %s", value);
				} else if(given.place == HANDED_RAX) {
					emit("movq %%rdx, %s", value);
				} else {
					store_imm(value, given.imm);
				}
				emit("movb $0, %s", tag);
			} else {
				emit("movups %s, %%xmm0", value_of(a));
				emit("movups %%xmm0, %s", value);
			}
		}
		break;
		case OP_BASTORE: {
			bool    constant = given_in(a, HANDED_IMM);
			int64_t byte     = constant ? given.imm : 0;
			if(given_in(a, HANDED_RAX)) {
				emit("movq %%rax, %%rdx");
			} else if(!constant) {
				load_int(a, "%rdx", "%edx");
			}
			array_operands(b, c);
			if(constant) {
				emit("movb $%d, %s", (int)(int8_t)(byte & 0xff), element(0));
			} else {
				emit("movb %%dl, %s", element(0));
			}
		}
		break;
		case OP_ALEN:
			load_int(b, "%rax", "%eax");
			emit("movq %d(%%rax), %%rax", RT_OBJ_COUNT);
			int_result(a);
		break;

		/*
			Classes are numbered depth first, so an object is an instance of
			class C when its class index is in [C, C.last]: one unsigned
			comparison. Arrays have the class index CHIP_NONE.
		*/
		case OP_INSTANCEOF:
			load_int(b, "%rax", "%eax");
			emit("xorl %%ecx, %%ecx");
			emit("testq %%rax, %%rax");
			emit("je 1f");
			emit("movl %d(%%rax), %%eax", RT_OBJ_CLASS);
			emit("subl $%" PRId64 ", %%eax", c);
			emit("cmpl $%" PRId64 ", %%eax", (int64_t)program->classes[c].last - c);
			emit("setbe %%cl");
			fprintf(out, "1:\n");
			emit("movl %%ecx, %%eax");
			int_result(a);
		break;
		case OP_CHECKCAST:
			load_int(a, "%rax", "%eax");
			emit("testq %%rax, %%rax");
			emit("je 1f");
			emit("movl %d(%%rax), %%ecx", RT_OBJ_CLASS);
			emit("subl $%" PRId64 ", %%ecx", b);
			emit("cmpl $%" PRId64 ", %%ecx", (int64_t)program->classes[b].last - b);
			emit("ja .Lcast%u_%u", current, ncast_sites);
			fprintf(out, "1:\n");
			cast_sites = xrealloc(cast_sites, sizeof(uint32_t) * (ncast_sites + 1));
			cast_sites[ncast_sites++] = (uint32_t)b;
			uses_casts = true;
		break;

		default:
			chip_error("internal error: no translation for opcode %d", (int)op);
	}
}

/* the instruction as a comment in the assembly, like "# 0012 add r1, r2, r3" */
static void describe(chip_insn_t *insn) {
	const char *format = chip_opcodes[insn->op].format;
	fprintf(out, "\t# %04x %s", insn->addr, chip_opcodes[insn->op].mnemonic);
	for(int n = 0; format[n]; n++) {
		fputs(n ? ", " : " ", out);
		switch(format[n]) {
			case 'd': case 'r': case 'b': case 'o': fprintf(out, "r%" PRId64, insn->arg[n]); break;
			case 'l': fprintf(out, "L%04x", code.insns[insn->target].addr); break;
			case 't': fprintf(out, "%u targets", insn->ntable - 1); break;
			default:  fprintf(out, "%" PRId64, insn->arg[n]); break;
		}
	}
	fputc('\n', out);
}

static void compile_method(uint32_t m) {
	if(!chip_method_decode(program, m, &code)) {
		exit(1);
	}

	current     = m;
	method      = &program->methods[m];
	words       = (method->nregs + 63) / 64;
	uses_bounds = false;
	uses_null   = false;
	ncast_sites = 0;
	nswitches   = 0;

	targeted = xrealloc(targeted, sizeof(bool) * (code.count + 1));
	memset(targeted, 0, sizeof(bool) * (code.count + 1));
	for(uint32_t i = 0; i < code.count; i++) {
		if(code.insns[i].target >= 0) {
			targeted[code.insns[i].target] = true;
		}
		for(uint32_t t = 0; t < code.insns[i].ntable; t++) {
			targeted[code.insns[i].table[t]] = true;
		}
	}

	find_live_registers();
	bool references = find_int_registers();

	fprintf(out, "\n# %s\n", method->name);
	fprintf(out, "chip_m%u:\n", m);

	/* a frame that can hold references raises the end of the slots the collector scans, see runtime.h */
	if(references) {
		emit("leaq %" PRId64 "(%%rbx), %%rax", offset_of(method->nregs));
		emit("cmpq chip_rt_stack_top(%%rip), %%rax");
		emit("jbe 1f");
		emit("movq %%rax, chip_rt_stack_top(%%rip)");
		fprintf(out, "1:\n");
	}
	for(uint32_t r = 0; r < method->nregs; r++) {
		if(int_regs[r]) {
			emit("movb $0, %s", tag_of(r));
		}
	}

	given.place = HANDED_NONE;
	for(uint32_t i = 0; i < code.count; i++) {
		if(targeted[i]) {
			fprintf(out, "%s:\n", label_of((int32_t)i));
		}
		describe(&code.insns[i]);

		next_use      = hand_over(i);
		handing.place = HANDED_NONE;
		compile_insn(&code.insns[i]);
		given = handing;
	}

	/* out of line failure paths, the return address tells the runtime which method failed */
	if(uses_bounds) {
		fprintf(out, ".Lbounds%u:\n", m);
		emit("call chip_rt_bounds_trap");
	}
	if(uses_null) {
		fprintf(out, ".Lnull%u:\n", m);
		emit("call chip_rt_null_trap");
	}
	for(uint32_t c = 0; c < ncast_sites; c++) {
		fprintf(out, ".Lcast%u_%u:\n", m, c);
		emit("movl $%u, %%esi", cast_sites[c]);
		emit("movl $.Lclass_names, %%edx");
		emit("call chip_rt_cast_trap");
	}

	chip_code_free(&code);
}

static void emit_bytes(const char *data, uint32_t length) {
	for(uint32_t i = 0; i < length; i++) {
		fprintf(out, i % 16 == 0 ? "\t.byte %u" : ",%u", (unsigned char)data[i]);
		if(i % 16 == 15 || i + 1 == length) {
			fputc('\n', out);
		}
	}
}

static void compile_program(void) {
	fprintf(out, "# generated by chip-native\n");
	fprintf(out, "\t.text\n");
	fprintf(out, "\t.globl chip_native_code_start, chip_native_code_end\n");
	fprintf(out, "chip_native_code_start:\n");

	for(uint32_t m = 0; m < program->nmethods; m++) {
		compile_method(m);
	}

	fprintf(out, "chip_native_code_end:\n");

	fprintf(out, "\n# entry point\n");
	fprintf(out, "\t.globl main\n");
	fprintf(out, "main:\n");
	/* argc and argv arrive in %edi and %rsi and go on to the runtime */
	emit("pushq %%rbx");
	emit("call chip_rt_init_native");
	if(program->nstatics > 0) {
		emit("movl $.Lstatics, %%edi");
		emit("movl $%u, %%esi", program->nstatics);
		emit("call chip_rt_set_statics");
	}
	/* main() runs in the first frame with a null 'this' */
	emit("movq chip_rt_stack_base(%%rip), %%rbx");
	emit("subq $%d, %%rbx", -BIAS);
	call(0, text("chip_m%u", program->entry));
	emit("xorl %%eax, %%eax");
	emit("popq %%rbx");
	emit("ret");

	fprintf(out, "\n\t.section .rodata\n");

	/* with -g, a method table for runtime errors: offsets to each method's code and name */
	fprintf(out, "\t.globl chip_native_methods, chip_native_methods_end\n");
	fprintf(out, "\t.p2align 2\n");
	fprintf(out, "chip_native_methods:\n");
	for(uint32_t m = 0; debug_names && m < program->nmethods; m++) {
		emit(".long chip_m%u - ., .Lname%u - .", m, m);
	}
	fprintf(out, "chip_native_methods_end:\n");

	for(uint32_t c = 0; c < program->nconstants; c++) {
		fprintf(out, ".Lstr%u:\n", c);
		emit(".long %u", program->constants[c].length);
		emit_bytes(program->constants[c].data, program->constants[c].length);
	}
	for(uint32_t m = 0; debug_names && m < program->nmethods; m++) {
		fprintf(out, ".Lname%u:\n", m);
		emit_bytes(program->methods[m].name, (uint32_t)strlen(program->methods[m].name) + 1);
	}

	/* each class's vtable: method addresses by virtual slot */
	if(uses_vtables) {
		fprintf(out, "\t.p2align 3\n");
		fprintf(out, ".Lvtables:\n");
		for(uint32_t c = 0; c < program->nclasses; c++) {
			if(program->classes[c].nvtable > 0) {
				emit(".quad .Lvtable%u", c);
			} else {
				emit(".quad 0");
			}
		}
		for(uint32_t c = 0; c < program->nclasses; c++) {
			chip_class_t *class = &program->classes[c];
			if(class->nvtable == 0) {
				continue;
			}
			fprintf(out, ".Lvtable%u:\n", c);
			for(uint32_t s = 0; s < class->nvtable; s++) {
				if(class->vtable[s] == CHIP_NONE) {
					emit(".quad 0");
				} else {
					emit(".quad chip_m%u", class->vtable[s]);
				}
			}
		}
	}

	/* class names for failed casts */
	if(uses_casts) {
		fprintf(out, "\t.p2align 3\n");
		fprintf(out, ".Lclass_names:\n");
		for(uint32_t c = 0; c < program->nclasses; c++) {
			emit(".quad .Lclass_name%u", c);
		}
		for(uint32_t c = 0; c < program->nclasses; c++) {
			fprintf(out, ".Lclass_name%u:\n", c);
			emit_bytes(program->classes[c].name, (uint32_t)strlen(program->classes[c].name) + 1);
		}
	}

	if(program->nstatics > 0) {
		fprintf(out, "\n\t.section .bss\n");
		fprintf(out, "\t.p2align 4\n");
		fprintf(out, ".Lstatics:\n");
		emit(".zero %u", program->nstatics * RT_SLOT_SIZE);
	}

	fprintf(out, "\n\t.section .note.GNU-stack,\"\",@progbits\n");
}

/*
	driver
*/

static void usage(const char *name) {
	fprintf(stderr,
		"usage: %s <program> [-o <executable>] [-S] [-g]\n"
		"\n"
		"  Compiles a Chip bytecode program (made by chipc) to a\n"
		"  native x86-64 Linux executable.\n"
		"\n"
		"  -o <file> output executable (default a.native)\n"
		"  -S        write the assembly to <file>.s and stop\n"
		"  -g        name the failing method in runtime errors (costs some size)\n"
		"\n"
		"  CC sets the assembler and linker driver (default cc), CHIP_RUNTIME\n"
		"  the path of libchiprt.a (default: next to %s).\n",
		name, name);
	exit(2);
}

/* libchiprt.a next to this executable */
static char *find_runtime(void) {
	const char *env = getenv("CHIP_RUNTIME");
	if(env && *env) {
		return xstrdup(env);
	}

	char    exe[PATH_MAX];
	ssize_t length = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	if(length > 0) {
		exe[length] = '\0';
		char *slash = strrchr(exe, '/');
		if(slash) {
			slash[1] = '\0';
			char *path = xmalloc(strlen(exe) + 16);
			sprintf(path, "%slibchiprt.a", exe);
			if(access(path, R_OK) == 0) {
				return path;
			}
			free(path);
		}
	}

	return xstrdup("libchiprt.a");
}

static int run(char *const argv[]) {
	pid_t pid;
	int   status;

	if(posix_spawnp(&pid, argv[0], NULL, NULL, argv, environ) != 0) {
		fprintf(stderr, "error: cannot run %s\n", argv[0]);
		return -1;
	}
	if(waitpid(pid, &status, 0) < 0) {
		return -1;
	}
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int main(int argc, char *argv[]) {
	const char *input    = NULL;
	const char *output   = "a.native";
	bool        assembly = false;

	for(int i = 1; i < argc; i++) {
		if(strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
			output = argv[++i];
		} else if(strcmp(argv[i], "-S") == 0) {
			assembly = true;
		} else if(strcmp(argv[i], "-g") == 0) {
			debug_names = true;
		} else if(argv[i][0] != '-' && !input) {
			input = argv[i];
		} else {
			usage(argv[0]);
		}
	}
	if(!input) {
		usage(argv[0]);
	}

	chip_program_t loaded;
	if(!chip_program_read(&loaded, input)) {
		return 1;
	}
	program = &loaded;

	char *asm_path;
	if(assembly) {
		asm_path = xmalloc(strlen(output) + 3);
		sprintf(asm_path, "%s.s", output);
		out = fopen(asm_path, "w");
	} else {
		/* a private temporary file, removed after linking */
		const char *tmp = getenv("TMPDIR");
		asm_path = xmalloc(strlen(tmp && *tmp ? tmp : "/tmp") + 32);
		sprintf(asm_path, "%s/chip-native-XXXXXX.s", tmp && *tmp ? tmp : "/tmp");
		int fd = mkstemps(asm_path, 2);
		out = fd < 0 ? NULL : fdopen(fd, "w");
	}
	if(!out) {
		chip_error("cannot write %s", asm_path);
	}

	compile_program();

	if(fclose(out) != 0) {
		chip_error("cannot write %s", asm_path);
	}

	if(assembly) {
		free(asm_path);
		chip_program_free(&loaded);
		return 0;
	}

	/*
		Link for size: no position independent code (absolute 32-bit
		addresses are shorter), unused runtime functions dropped, no build
		id, no symbols.
	*/
	const char *cc      = getenv("CC");
	char       *runtime = find_runtime();
	char       *cc_argv[] = {
		(char *)(cc && *cc ? cc : "cc"), "-o", (char *)output,
		"-no-pie", "-s", "-Wl,--gc-sections", "-Wl,--as-needed", "-Wl,-z,noseparate-code",
		"-Wl,-z,norelro", "-Wl,--build-id=none", "-Wl,--hash-style=gnu", "-Wl,--no-eh-frame-hdr",
		asm_path, runtime, "-lm", "-ldl", NULL
	};

	int status = run(cc_argv);

	if(status == 0) {
		/* notes and comments from the C startup files, not needed to run; skipped if strip is missing */
		char *strip_argv[] = {
			"strip", "-R", ".comment", "-R", ".annobin.notes", "-R", ".gnu.build.attributes",
			"-R", ".note.gnu.property", "-R", ".note.ABI-tag", (char *)output, NULL
		};
		run(strip_argv);
	}

	unlink(asm_path);
	free(asm_path);
	free(runtime);
	chip_program_free(&loaded);

	if(status != 0) {
		fprintf(stderr, "error: linking failed (is libchiprt.a built? set CHIP_RUNTIME to its path)\n");
		return 1;
	}
	return 0;
}
