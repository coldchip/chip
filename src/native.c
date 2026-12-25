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

	Values stay in machine registers where that pays. Each bytecode
	register's values are split into webs, the definitions that reach the
	same reads, and a linear scan gives the webs used most, weighted by
	loop depth, one of 11 general or 14 xmm registers for their live range
	(allocate_registers()). A web that only ever gets numbers then lives
	only in its machine register; any other web, parameters included,
	also keeps its slot up to date whenever it lives across a call or is
	copied as a whole slot, so the collector still finds every reference
	in the frame. After a call, which clobbers the machine registers, the
	webs that live across it wait in their slots until an instruction
	needs them in a register (park()). Arguments and results still pass
	through the slots, and the frame layout is the interpreter's.

	The other webs live in their slots: an instruction loads them, computes
	in %rax or %xmm0 and stores the result back, a number and its tag in
	one 16-byte store (store_number()). A result that only the next
	instruction reads is handed to it instead, in a machine register, as a
	constant, or as a condition in the flags. So "li t, 10; blt i, t, L"
	becomes "cmpq $10, i; jl L", and a field that is loaded to be added is
	never stored.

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

/* array accesses whose array and index are not in %rax and %rcx: each gets a failure stub that moves them there */
typedef struct bounds_site_t {
	char     base[8];
	char     index[8];      /* empty for a constant index */
	int64_t  constant;
} bounds_site_t;

static bounds_site_t  *bounds_sites;
static uint32_t        nbounds_sites;
static uint32_t        nswitches;

static handed_t        given;         /* what the previous instruction handed to the current one */
static handed_t        handing;       /* what the current one hands to the next */
static int             next_use;      /* how the next instruction reads the current one's result, -1 if it is stored */

/*
	Machine registers for bytecode registers, see allocate_registers().
	%rax, %rcx, %rdx, %xmm0 and %xmm1 are scratch, %rbx is the frame.
	The first GPR_PRESERVED general registers survive calls into C.
*/
#define NGPR           11
#define NXMM           14
#define GPR_PRESERVED  5
#define IN_MEMORY      (-1)
#define XMM_BASE       16             /* location XMM_BASE + n is xmm_names[n] */

static const char *const gpr64[NGPR] = { "%rbp", "%r12", "%r13", "%r14", "%r15", "%rsi", "%rdi", "%r8", "%r9", "%r10", "%r11" };
static const char *const gpr32[NGPR] = { "%ebp", "%r12d", "%r13d", "%r14d", "%r15d", "%esi", "%edi", "%r8d", "%r9d", "%r10d", "%r11d" };
static const char *const xmm_names[NXMM] = {
	"%xmm2", "%xmm3", "%xmm4", "%xmm5", "%xmm6", "%xmm7", "%xmm8", "%xmm9",
	"%xmm10", "%xmm11", "%xmm12", "%xmm13", "%xmm14", "%xmm15"
};

/*
	Webs: a bytecode register's values that flow to the same uses, found
	from reaching definitions. Instructions name webs instead of
	registers once find_webs() has run, except for the frame base of
	calls and syscalls, and each web keeps its register's slot.
*/
static int64_t         nwebs;
static int64_t        *home;          /* per web: the register whose slot it uses */
static int64_t        *param_web;     /* per parameter: the web of the value the caller passes */
static int64_t        *result_web;    /* per instruction: the web a call or syscall writes, -1 */
static int64_t        *arg_start;     /* per instruction: where its arguments' webs start in arg_webs */
static int64_t        *arg_webs;

static int            *location;      /* per web: IN_MEMORY, a GPR index or XMM_BASE + an xmm index */
static bool           *noref;         /* per web: never a reference, so its machine register alone holds it */
static uint32_t       *loop_depth;    /* per instruction: how many loops contain it */
static uint32_t        current_insn;  /* the instruction being compiled */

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

/* the value and the tag in the slot of register r */
static const char *slot_value(int64_t r) {
	return offset_of(r) ? text("%" PRId64 "(%%rbx)", offset_of(r)) : "(%rbx)";
}

static const char *slot_tag(int64_t r) {
	return text("%" PRId64 "(%%rbx)", offset_of(r) + RT_SLOT_TAG);
}

/* the same for web w, in its register's slot */
static const char *value_of(int64_t w) {
	return slot_value(home[w]);
}

static const char *tag_of(int64_t w) {
	return slot_tag(home[w]);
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

/* a web's tag, unless its slot's is always 0 */
static void clear_tag(int64_t w) {
	if(!int_regs[home[w]]) {
		emit("movb $0, %s", tag_of(w));
	}
}

/*
	Writes a number and the tag 0 to the slot 'to' as one 16-byte store,
	through the xmm register 'scratch' ('from' may be it). A load of the
	slot soon after, of the value or of the whole slot, then takes its
	data straight from the store. A 16-byte load cannot take it from an
	8-byte store of the value and a 1-byte store of the tag: it waits
	until both reach the cache, which stalls a callee copying an argument
	the caller has just written, or a caller copying a result.
*/
static void store_number(const char *from, const char *to, const char *scratch) {
	emit("movq %s, %s", from, scratch);    /* clears the upper half, the tag */
	emit("movups %s, %s", scratch, to);
}

/* the number in 'from' to web w's slot: also its tag, unless that is always 0 */
static void store_to_slot(int64_t w, const char *from) {
	if(int_regs[home[w]]) {
		emit(from[1] == 'x' ? "movsd %s, %s" : "movq %s, %s", from, value_of(w));
	} else {
		store_number(from, value_of(w), "%xmm0");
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

static int64_t *scratch_reads;   /* room for the webs any instruction of the method reads */
static int64_t *scratch_next;    /* and for its successors */

/* the instructions control can go to after instruction i: up to 2 + its table */
static uint32_t successors(uint32_t i, int64_t *next) {
	chip_insn_t *insn  = &code.insns[i];
	uint32_t     count = 0;
	bool falls_through = insn->op != OP_J && insn->op != OP_RET && insn->op != OP_SWITCH && i + 1 < code.count;
	if(falls_through) {
		next[count++] = i + 1;
	}
	if(insn->target >= 0) {
		next[count++] = insn->target;
	}
	for(uint32_t t = 0; t < insn->ntable; t++) {
		next[count++] = insn->table[t];
	}
	return count;
}

/* the original operands of each instruction, before find_webs() renames them, for the comments in the assembly */
static int64_t (*original)[CHIP_MAX_OPERANDS];

static int64_t find_root(int64_t *parent, int64_t x) {
	while(parent[x] != x) {
		parent[x] = parent[parent[x]];
		x = parent[x];
	}
	return x;
}

/*
	Splits registers into webs. Each write of a register is a definition,
	and each parameter has one at the start; reaching definitions tell
	which definitions a read can see, and the definitions any one read
	sees are one web. A call's definitions are its result, and it ends
	the registers past it, which the callee overwrites.
*/
static void find_webs(void) {
	int64_t  nregs = method->nregs;
	uint32_t count = code.count;

	/* the definitions: the parameters, then each instruction's writes */
	int64_t  ndefs    = nregs;
	int64_t *def_reg  = xmalloc(sizeof(int64_t) * (nregs + count + 1));
	int64_t *first    = xmalloc(sizeof(int64_t) * (count + 1));   /* the instruction's definition, -1 for none */
	for(int64_t r = 0; r < nregs; r++) {
		def_reg[r] = r;
	}
	for(uint32_t i = 0; i < count; i++) {
		chip_registers_t use;
		chip_insn_registers(program, &code.insns[i], &use);
		first[i] = -1;
		if(use.nwrites > 0) {
			first[i] = ndefs;
			def_reg[ndefs++] = use.writes[0];
		}
	}
	/* definitions per register, to kill them */
	size_t    dwords = (size_t)(ndefs + 63) / 64;
	uint64_t *of_reg = xcalloc((size_t)nregs * dwords + 1, sizeof(uint64_t));
	for(int64_t d = 0; d < ndefs; d++) {
		put_in_set(of_reg + (size_t)def_reg[d] * dwords, d, true);
	}

	/* reaching definitions, forward until nothing changes; the parameters' reach the start, the other registers' start undefined */
	uint64_t *in  = xcalloc((size_t)(count + 1) * dwords, sizeof(uint64_t));
	uint64_t *out = xmalloc(sizeof(uint64_t) * dwords);
	for(int64_t r = 0; r < method->nparams; r++) {
		put_in_set(in, r, true);
	}
	for(bool changed = true; changed; ) {
		changed = false;
		for(uint32_t i = 0; i < count; i++) {
			chip_registers_t use;
			chip_insn_registers(program, &code.insns[i], &use);
			memcpy(out, in + (size_t)i * dwords, sizeof(uint64_t) * dwords);
			for(int k = 0; k < use.nwrites; k++) {
				for(size_t w = 0; w < dwords; w++) {
					out[w] &= ~of_reg[(size_t)use.writes[k] * dwords + w];
				}
			}
			for(int64_t r = use.clobbered; r >= 0 && r < nregs; r++) {
				for(size_t w = 0; w < dwords; w++) {
					out[w] &= ~of_reg[(size_t)r * dwords + w];
				}
			}
			if(first[i] >= 0) {
				put_in_set(out, first[i], true);
			}
			int64_t *next  = scratch_next;
			uint32_t nnext = successors(i, next);
			for(uint32_t k = 0; k < nnext; k++) {
				uint64_t *to = in + (size_t)next[k] * dwords;
				for(size_t w = 0; w < dwords; w++) {
					if((to[w] | out[w]) != to[w]) {
						to[w] |= out[w];
						changed = true;
					}
				}
			}
		}
	}

	/* the definitions each read can see are one web */
	int64_t *parent = xmalloc(sizeof(int64_t) * (ndefs + 1));
	for(int64_t d = 0; d < ndefs; d++) {
		parent[d] = d;
	}
	for(uint32_t i = 0; i < count; i++) {
		chip_registers_t use;
		chip_insn_registers(program, &code.insns[i], &use);
		int64_t *reads  = scratch_reads;
		int      nreads = 0;
		for(int k = 0; k < use.nreads; k++) {
			reads[nreads++] = use.reads[k];
		}
		for(int64_t r = use.args; r < use.args + use.nargs; r++) {
			reads[nreads++] = r;
		}
		for(int k = 0; k < nreads; k++) {
			int64_t root = -1;
			for(size_t w = 0; w < dwords; w++) {
				uint64_t seen = in[(size_t)i * dwords + w] & of_reg[(size_t)reads[k] * dwords + w];
				while(seen) {
					int64_t d = (int64_t)(w * 64) + __builtin_ctzll(seen);
					seen &= seen - 1;
					int64_t other = find_root(parent, d);
					if(root < 0) {
						root = other;
					} else if(other != root) {
						parent[other] = root;
					}
				}
			}
		}
	}

	/* number the webs, and name them in the instructions */
	int64_t *web_of = xmalloc(sizeof(int64_t) * (ndefs + 1));
	for(int64_t d = 0; d < ndefs; d++) {
		web_of[d] = -1;
	}
	nwebs = 0;
	home  = xrealloc(home, sizeof(int64_t) * (ndefs + 1));
	for(int64_t d = 0; d < ndefs; d++) {
		int64_t root = find_root(parent, d);
		if(web_of[root] < 0) {
			web_of[root] = nwebs;
			home[nwebs++] = def_reg[d];
		}
		web_of[d] = web_of[root];
	}

	param_web  = xrealloc(param_web, sizeof(int64_t) * (nregs + 1));
	result_web = xrealloc(result_web, sizeof(int64_t) * (count + 1));
	arg_start  = xrealloc(arg_start, sizeof(int64_t) * (count + 2));
	original   = xrealloc(original, sizeof(original[0]) * (count + 1));
	for(int64_t r = 0; r < nregs; r++) {
		param_web[r] = web_of[r];
	}
	int64_t nargs = 0;
	for(uint32_t i = 0; i < count; i++) {
		chip_registers_t use;
		chip_insn_registers(program, &code.insns[i], &use);
		nargs += use.nargs;
	}
	arg_webs = xrealloc(arg_webs, sizeof(int64_t) * (nargs + 1));
	nargs = 0;
	for(uint32_t i = 0; i < count; i++) {
		chip_insn_t     *insn   = &code.insns[i];
		const char      *format = chip_opcodes[insn->op].format;
		chip_registers_t use;
		chip_insn_registers(program, insn, &use);
		memcpy(original[i], insn->arg, sizeof(original[i]));

		/* the web a read of r here sees: the web of any definition of r that reaches it */
		#define READ_WEB(r, into) do { \
			into = -1; \
			for(size_t w_ = 0; w_ < dwords && into < 0; w_++) { \
				uint64_t seen_ = in[(size_t)i * dwords + w_] & of_reg[(size_t)(r) * dwords + w_]; \
				if(seen_) { \
					into = web_of[(int64_t)(w_ * 64) + __builtin_ctzll(seen_)]; \
				} \
			} \
			if(into < 0) { \
				/* read before any write, which the verifier rules out on paths that run: a web of its own */ \
				home = xrealloc(home, sizeof(int64_t) * (nwebs + 1)); \
				home[nwebs] = (r); \
				into = nwebs++; \
			} \
		} while(0)

		arg_start[i] = nargs;
		for(int64_t r = use.args; r < use.args + use.nargs; r++) {
			int64_t web;
			READ_WEB(r, web);
			arg_webs[nargs++] = web;
		}
		result_web[i] = -1;
		for(int k = 0; format[k] && format[k] != 't'; k++) {
			if(format[k] == 'r') {
				int64_t web;
				READ_WEB(insn->arg[k], web);
				insn->arg[k] = web;
			} else if(format[k] == 'd') {
				insn->arg[k] = web_of[first[i]];
			} else if(format[k] == 'b') {
				/* the frame base stays a register; what the call writes there is a web */
				result_web[i] = web_of[first[i]];
			}
		}
		#undef READ_WEB
	}
	arg_start[count] = nargs;

	free(def_reg);
	free(first);
	free(of_reg);
	free(in);
	free(out);
	free(parent);
	free(web_of);
}

/* the webs instruction i reads and the one it writes, -1 for none */
static int web_reads(uint32_t i, int64_t *reads) {
	chip_insn_t *insn   = &code.insns[i];
	const char  *format = chip_opcodes[insn->op].format;
	int          n      = 0;
	for(int k = 0; format[k] && format[k] != 't'; k++) {
		if(format[k] == 'r') {
			reads[n++] = insn->arg[k];
		}
	}
	for(int64_t a = arg_start[i]; a < arg_start[i + 1]; a++) {
		reads[n++] = arg_webs[a];
	}
	return n;
}

static int64_t web_write(uint32_t i) {
	chip_insn_t *insn   = &code.insns[i];
	const char  *format = chip_opcodes[insn->op].format;
	for(int k = 0; format[k] && format[k] != 't'; k++) {
		if(format[k] == 'd') {
			return insn->arg[k];
		}
	}
	return result_web[i];
}

/*
	live[i]: the webs that some path after instruction i reads before
	writing them. Computed backwards until nothing changes.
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
			int64_t write = web_write(i);
			if(write >= 0) {
				put_in_set(in, write, false);
			}
			int64_t *reads  = scratch_reads;
			int      nreads = web_reads(i, reads);
			for(int n = 0; n < nreads; n++) {
				put_in_set(in, reads[n], true);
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
		}
	}
	return references;
}

/*
	register allocation

	Every web keeps its register's slot in the frame, and the ones worth
	it also get a machine register, chosen by linear scan over their live
	ranges: from the first instruction where one is written or live to
	the last, in the order of the code, so two webs that are ever live at
	the same time get different machine registers. Its value is in the
	machine register, and

	- for a web that never holds a reference (noref), only there: its
	  slot goes out of date, which the collector does not mind, since a
	  slot only ever holds what was written to it, and a reference there
	  is one it has kept alive (see runtime.h);
	- for one that can hold a reference and lives across a call or is
	  read as a whole slot (in_slot), also in the slot: every write goes
	  to both, so the collector sees every reference in the frame at
	  every call. The collector does not move objects, so a reference in
	  a register that a call into C keeps is still good after it.

	Chip methods use every machine register, so a call saves the noref
	webs live across it to their slots and loads every web live across
	it again after it. Calls into C (syscalls, allocation, fmod) keep
	%rbp and %r12 to %r15, so only the others are saved around those. A
	web gets a machine register when its uses, weighted by how deep in
	loops they are, outweigh those saves, and a busier web takes the
	register of one that gains less from it.
*/

static int hand_over(uint32_t i);
static use_t operand_use(const chip_insn_t *insn, int n);

/* instructions that call Chip code, and ones that call the runtime's C code */
static bool calls_chip(opcode_t op) {
	return op == OP_CALL || op == OP_CALLVIRT;
}

static bool calls_c(opcode_t op) {
	return op == OP_SYSCALL || op == OP_NEW || op == OP_NEWARRAY || op == OP_LDSTR || op == OP_FREM;
}

/* how an instruction reads operand n: as an integer, a float, an object, or any slot */
typedef enum { READ_ANY, READ_INT, READ_FLOAT, READ_OBJECT } read_kind_t;

static read_kind_t read_kind(const chip_insn_t *insn, int n) {
	switch(insn->op) {
		case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_REM:
		case OP_AND: case OP_OR: case OP_XOR: case OP_SLL: case OP_SRA:
		case OP_ADDI: case OP_ANDI: case OP_ORI: case OP_XORI: case OP_SLLI: case OP_SRAI:
		case OP_NEG: case OP_SLT: case OP_SLE: case OP_I2F: case OP_SWITCH:
		case OP_BLT: case OP_BGE: case OP_NEWARRAY:
			return READ_INT;
		case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: case OP_FREM:
		case OP_FNEG: case OP_FEQ: case OP_FLT: case OP_FLE: case OP_F2I:
			return READ_FLOAT;
		case OP_GETFIELD: case OP_ALEN: case OP_INSTANCEOF: case OP_CHECKCAST:
			return READ_OBJECT;
		case OP_PUTFIELD:
			return n == 1 ? READ_OBJECT : READ_ANY;
		case OP_ALOAD: case OP_BALOAD:
			return n == 1 ? READ_OBJECT : READ_INT;
		case OP_ASTORE:
			return n == 1 ? READ_OBJECT : n == 2 ? READ_INT : READ_ANY;
		case OP_BASTORE:
			return n == 1 ? READ_OBJECT : READ_INT;
		default:
			/* mv, ret, putstatic, and comparisons for equality, which take references too */
			return READ_ANY;
	}
}

/* whether the instruction's result is a float, an integer, or a slot that can be anything */
static read_kind_t result_kind(opcode_t op) {
	switch(op) {
		case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: case OP_FREM: case OP_FNEG: case OP_I2F:
			return READ_FLOAT;
		case OP_LI: case OP_MV: case OP_LDSTR: case OP_NEW: case OP_NEWARRAY:
		case OP_GETFIELD: case OP_GETSTATIC: case OP_ALOAD: case OP_CALL: case OP_CALLVIRT: case OP_SYSCALL:
			return READ_ANY;
		default:
			return READ_INT;
	}
}

/* whether what the instruction writes is never a reference: a constant (null is 0 with tag 0) or a number it computes */
static bool writes_number(const chip_insn_t *insn) {
	switch(insn->op) {
		case OP_MV:
			return noref[insn->arg[1]];
		case OP_LDSTR: case OP_NEW: case OP_NEWARRAY: case OP_GETFIELD: case OP_GETSTATIC:
		case OP_ALOAD: case OP_CALL: case OP_CALLVIRT: case OP_SYSCALL:
			return false;
		default:
			return true;
	}
}

/* 8 to the power of a loop depth, up to 8^5: how often an instruction runs, roughly */
static int64_t frequency_at(uint32_t depth) {
	int64_t w = 1;
	for(uint32_t d = 0; d < depth && d < 5; d++) {
		w *= 8;
	}
	return w;
}

static int64_t frequency(uint32_t i) {
	return frequency_at(loop_depth[i]);
}

/* a loop runs from the instruction jumps go back to, to the last of those jumps */
static void find_loops(void) {
	int64_t *loop_end = xmalloc(sizeof(int64_t) * (code.count + 1));
	for(uint32_t i = 0; i < code.count; i++) {
		loop_end[i] = -1;
	}
	for(uint32_t i = 0; i < code.count; i++) {
		chip_insn_t *insn = &code.insns[i];
		for(uint32_t s = 0; s < 1 + insn->ntable; s++) {
			int64_t t = s == 0 ? insn->target : insn->table[s - 1];
			if(t >= 0 && t <= (int64_t)i && loop_end[t] < (int64_t)i) {
				loop_end[t] = i;
			}
		}
	}
	loop_depth = xrealloc(loop_depth, sizeof(uint32_t) * (code.count + 1));
	memset(loop_depth, 0, sizeof(uint32_t) * (code.count + 1));
	for(uint32_t t = 0; t < code.count; t++) {
		for(int64_t k = t; k <= loop_end[t]; k++) {
			loop_depth[k]++;
		}
	}
	free(loop_end);

	/*
		A straight run of code with a call in it counts one loop level
		less: in a loop it is often the side path, and the call costs more
		than what registers would save there.
	*/
	for(uint32_t first = 0; first < code.count; ) {
		uint32_t last = first;
		bool     call = false;
		for(;;) {
			opcode_t op = code.insns[last].op;
			call = call || calls_chip(op);
			bool ends = op == OP_J || op == OP_RET || op == OP_SWITCH || code.insns[last].target >= 0;
			if(ends || last + 1 >= code.count || targeted[last + 1]) {
				break;
			}
			last++;
		}
		/* and one that returns runs once per call of the method */
		bool returns = code.insns[last].op == OP_RET;
		for(uint32_t k = first; (call || returns) && k <= last; k++) {
			loop_depth[k] = returns ? 0 : loop_depth[k] > 0 ? loop_depth[k] - 1 : 0;
		}
		first = last + 1;
	}
}

typedef struct range_t {
	int64_t  reg;
	int32_t  start, end;
	int64_t  value;        /* the accesses a machine register saves, weighted */
	int64_t  chip_cost;    /* saving and loading it around Chip calls */
	int64_t  c_cost;       /* around calls into C, unless it is in a preserved register */
	bool     xmm;
} range_t;

static int compare_starts(const void *a, const void *b) {
	const range_t *x = a, *y = b;
	return x->start != y->start ? (x->start < y->start ? -1 : 1) : (x->reg < y->reg ? -1 : x->reg > y->reg);
}

/* what a range gains in machine register loc */
static int64_t gain(const range_t *range, int loc) {
	bool preserved = loc < GPR_PRESERVED;
	return range->value - range->chip_cost - (preserved ? 0 : range->c_cost);
}

static bool *in_slot;   /* per web: its slot is kept up to date too, as it can hold a reference that must be there */

static void allocate_registers(void) {
	int64_t n = nwebs;
	location  = xrealloc(location, sizeof(int) * (n + 1));
	noref     = xrealloc(noref, sizeof(bool) * (n + 1));
	in_slot   = xrealloc(in_slot, sizeof(bool) * (n + 1));
	for(int64_t w = 0; w < n; w++) {
		location[w] = IN_MEMORY;
	}
	find_loops();

	bool    *slot_read = xcalloc(n + 1, sizeof(bool));
	bool    *reg_read  = xcalloc(n + 1, sizeof(bool));
	bool    *crosses   = xcalloc(n + 1, sizeof(bool));
	bool    *is_param  = xcalloc(n + 1, sizeof(bool));
	range_t *ranges    = xcalloc(n + 1, sizeof(range_t));
	int64_t *floats    = xcalloc(n + 1, sizeof(int64_t));
	int64_t *ints      = xcalloc(n + 1, sizeof(int64_t));
	for(int64_t w = 0; w < n; w++) {
		ranges[w].reg   = w;
		ranges[w].start = INT32_MAX;
		ranges[w].end   = -1;
	}
	for(uint32_t r = 0; r < method->nparams; r++) {
		is_param[param_web[r]] = true;
	}

	/* the webs read as a whole slot: copied, or an argument */
	for(uint32_t i = 0; i < code.count; i++) {
		chip_insn_t *insn   = &code.insns[i];
		const char  *format = chip_opcodes[insn->op].format;
		for(int k = 0; format[k] && format[k] != 't'; k++) {
			if(format[k] == 'r' && operand_use(insn, k) == USE_SLOT) {
				slot_read[insn->arg[k]] = true;
			}
		}
		for(int64_t a = arg_start[i]; a < arg_start[i + 1]; a++) {
			slot_read[arg_webs[a]] = true;
		}
	}
	/*
		A web is a number if everything written to it is. A parameter can
		always be a reference: being read as a number does not tell, as a
		cast of a reference to int reads it with "addi d, r, 0".
	*/
	for(int64_t w = 0; w < n; w++) {
		noref[w] = !is_param[w];
	}
	for(bool changed = true; changed; ) {
		changed = false;
		for(uint32_t i = 0; i < code.count; i++) {
			int64_t w = web_write(i);
			if(w >= 0 && noref[w] && !writes_number(&code.insns[i])) {
				noref[w] = false;
				changed = true;
			}
		}
	}

	/* reads that would use a machine register: whole-slot reads of a web that can be a reference read its slot */
	for(uint32_t i = 0; i < code.count; i++) {
		chip_insn_t *insn   = &code.insns[i];
		const char  *format = chip_opcodes[insn->op].format;
		for(int k = 0; format[k] && format[k] != 't'; k++) {
			if(format[k] == 'r' && (noref[insn->arg[k]] || operand_use(insn, k) != USE_SLOT)) {
				reg_read[insn->arg[k]] = true;
			}
		}
	}

	/* live ranges, accesses and the cost of calls; a result handed to the next instruction never touches its register */
	bool handed_in = false;
	for(uint32_t i = 0; i < code.count; i++) {
		chip_insn_t *insn   = &code.insns[i];
		const char  *format = chip_opcodes[insn->op].format;
		int64_t      freq   = frequency(i);
		bool         handed = hand_over(i) >= 0;
		int64_t      from   = handed_in ? code.insns[i - 1].arg[0] : -1;
		int64_t      write  = web_write(i);
		handed_in = handed;

		for(int k = 0; format[k] && format[k] != 't'; k++) {
			if(format[k] != 'r' || insn->arg[k] == from) {
				continue;
			}
			int64_t     w    = insn->arg[k];
			read_kind_t kind = read_kind(insn, k);
			ranges[w].value += noref[w] || operand_use(insn, k) != USE_SLOT ? freq : 0;
			floats[w] += kind == READ_FLOAT ? freq : 0;
			ints[w]   += kind == READ_INT || kind == READ_OBJECT ? freq : 0;
		}
		int64_t *reads  = scratch_reads;
		int      nreads = web_reads(i, reads);
		for(int k = 0; k < nreads; k++) {
			int64_t w = reads[k];
			ranges[w].start = ranges[w].start < (int32_t)i ? ranges[w].start : (int32_t)i;
			ranges[w].end   = ranges[w].end > (int32_t)i ? ranges[w].end : (int32_t)i;
		}
		if(write >= 0) {
			read_kind_t kind = result_kind(insn->op);
			/* a write saves a store, unless the slot gets it anyway, or nothing reads the register */
			ranges[write].value += !handed && reg_read[write] && (noref[write] || !slot_read[write]) ? freq : 0;
			floats[write] += kind == READ_FLOAT ? freq : 0;
			ints[write]   += kind == READ_INT ? freq : 0;
			ranges[write].start = ranges[write].start < (int32_t)i ? ranges[write].start : (int32_t)i;
			ranges[write].end   = ranges[write].end > (int32_t)i ? ranges[write].end : (int32_t)i;
		}
		bool chip = calls_chip(insn->op), c = calls_c(insn->op);
		for(int64_t w = 0; w < n; w++) {
			if(!is_live_after(i, w)) {
				continue;
			}
			ranges[w].start = ranges[w].start < (int32_t)i ? ranges[w].start : (int32_t)i;
			ranges[w].end   = ranges[w].end > (int32_t)i ? ranges[w].end : (int32_t)i;
			if(w != write && (chip || c)) {
				/* calls in loops are often on a side path, and the call itself costs more than the saves */
				int64_t cost = frequency_at(loop_depth[i] ? loop_depth[i] - 1 : 0) * (noref[w] ? 2 : 1);
				ranges[w].chip_cost += chip ? cost : 0;
				ranges[w].c_cost    += c ? cost : 0;
				crosses[w] = true;
			}
		}
	}
	/* a web that can hold a reference keeps its slot up to date when it is read as a slot or lives across a call */
	for(int64_t w = 0; w < n; w++) {
		in_slot[w] = !noref[w] && (slot_read[w] || crosses[w]);
	}

	/* the candidates, by where their ranges start */
	range_t *queue  = xmalloc(sizeof(range_t) * (n + 1));
	int64_t  queued = 0;
	for(int64_t w = 0; w < n; w++) {
		ranges[w].xmm = floats[w] > ints[w];
		if(ranges[w].end >= 0 && (gain(&ranges[w], 0) > 0 || gain(&ranges[w], GPR_PRESERVED) > 0)) {
			queue[queued++] = ranges[w];
		}
	}
	qsort(queue, (size_t)queued, sizeof(range_t), compare_starts);

	/* linear scan: each machine register holds one range at a time; a busier range takes it from a quieter one */
	const range_t *holder[XMM_BASE + NXMM] = { NULL };
	for(int64_t q = 0; q < queued; q++) {
		range_t *range = &queue[q];
		int      first = range->xmm ? XMM_BASE : 0;
		int      last  = range->xmm ? XMM_BASE + NXMM : NGPR;
		for(int loc = first; loc < last; loc++) {
			if(holder[loc] && holder[loc]->end < range->start) {
				holder[loc] = NULL;
			}
		}
		/* a free register: a preserved one for ranges across calls into C, the others first for the rest */
		int best = -1;
		for(int loc = first; loc < last; loc++) {
			if(!holder[loc] && gain(range, loc) > 0 && (best < 0 || gain(range, loc) > gain(range, best) ||
			   (gain(range, loc) == gain(range, best) && loc >= GPR_PRESERVED && best < GPR_PRESERVED))) {
				best = loc;
			}
		}
		if(best < 0) {
			/* or the register of the range that gains least from it, if this one gains more */
			for(int loc = first; loc < last; loc++) {
				if(holder[loc] && gain(holder[loc], loc) < gain(range, loc) &&
				   (best < 0 || gain(holder[loc], loc) < gain(holder[best], best))) {
					best = loc;
				}
			}
			if(best >= 0) {
				location[holder[best]->reg] = IN_MEMORY;
			}
		}
		if(best >= 0) {
			holder[best] = range;
			location[range->reg] = best;
		}
	}

	/* the slots of allocated webs get their tags when they are written, the prologue does not clear them */
	for(int64_t w = 0; w < n; w++) {
		if(location[w] != IN_MEMORY) {
			int_regs[home[w]] = false;
		}
	}

	free(slot_read);
	free(reg_read);
	free(crosses);
	free(is_param);
	free(ranges);
	free(floats);
	free(ints);
	free(queue);
}

static bool allocated(int64_t r) {
	return location[r] != IN_MEMORY;
}

static bool in_gpr(int64_t r) {
	return location[r] >= 0 && location[r] < XMM_BASE;
}

static bool in_xmm(int64_t r) {
	return location[r] >= XMM_BASE;
}

static const char *gpr_of(int64_t r) {
	return gpr64[location[r]];
}

static const char *gpr32_of(int64_t r) {
	return gpr32[location[r]];
}

static const char *xmm_of(int64_t r) {
	return xmm_names[location[r] - XMM_BASE];
}

/* whether a call clobbers the machine register of r: a Chip call all of them, a call into C all but the preserved ones */
static bool clobbered_by(int64_t r, bool chip_call) {
	return allocated(r) && (chip_call || location[r] >= GPR_PRESERVED);
}

/* r's machine register to its slot, with the tag of a number; %xmm0 can hold an operand of the call (fmod) */
static void save_register(int64_t r) {
	store_number(in_gpr(r) ? gpr_of(r) : xmm_of(r), value_of(r), "%xmm1");
}

static void load_register(int64_t r) {
	if(in_gpr(r)) {
		emit("movq %s, %s", value_of(r), gpr_of(r));
	} else {
		emit("movsd %s, %s", value_of(r), xmm_of(r));
	}
}

/*
	Around a call: the arguments must be in their slots, and the webs
	live across it whose machine registers the call clobbers are saved
	before and loaded after; the result, which the call writes to its
	slot, is loaded into its machine register.
*/
static void before_call(uint32_t i, bool chip_call) {
	int64_t write = web_write(i);
	for(int64_t a = arg_start[i]; a < arg_start[i + 1]; a++) {
		if(allocated(arg_webs[a]) && !in_slot[arg_webs[a]]) {
			save_register(arg_webs[a]);
		}
	}
	for(int64_t w = 0; w < nwebs; w++) {
		bool arg = false;
		for(int64_t a = arg_start[i]; a < arg_start[i + 1]; a++) {
			arg = arg || arg_webs[a] == w;
		}
		if(w != write && !arg && is_live_after(i, w) && noref[w] && clobbered_by(w, chip_call)) {
			save_register(w);
		}
	}
}

/*
	After a call, the webs it clobbered have their values in their slots:
	a number was saved before the call, and the slot of a web that can be
	a reference is always up to date. Instead of loading them all again
	right away, the code goes on with the slots, as if the webs had no
	machine register, until a jump, a branch or a label, where they are
	loaded, so that every path reaches an instruction with them in the
	same place. A call before that has nothing to save or load for them.
*/
static int     *parked_location;   /* per web: its machine register while it waits in its slot */
static int64_t *parked;
static int64_t  nparked;

static void park(int64_t w) {
	parked_location[w] = location[w];
	location[w] = IN_MEMORY;
	parked[nparked++] = w;
}

/* the parked webs back to their machine registers, loading those in 'live' (NULL for none) and those instruction 'reader' reads (-1 for none) */
static void unpark(const uint64_t *live_set, int64_t reader) {
	int64_t *reads  = scratch_reads;
	int      nreads = reader >= 0 ? web_reads((uint32_t)reader, reads) : 0;
	for(int64_t k = 0; k < nparked; k++) {
		int64_t w    = parked[k];
		bool    read = false;
		for(int n = 0; n < nreads; n++) {
			read = read || reads[n] == w;
		}
		location[w] = parked_location[w];
		if(read || (live_set && in_set(live_set, w))) {
			load_register(w);
		}
	}
	nparked = 0;
}

/* one parked web back to its machine register, loaded unless the instruction about to run only writes it */
static void unpark_one(int64_t w, bool load) {
	for(int64_t k = 0; k < nparked; k++) {
		if(parked[k] == w) {
			parked[k] = parked[--nparked];
			location[w] = parked_location[w];
			if(load) {
				load_register(w);
			}
			return;
		}
	}
}

static bool is_parked(int64_t w) {
	for(int64_t k = 0; k < nparked; k++) {
		if(parked[k] == w) {
			return true;
		}
	}
	return false;
}

/*
	Before instruction i: a parked web it reads as a number or an object
	is loaded first, and one it writes gets its register back, unless i
	is a call, which writes the slot. Reads of a whole slot, like the
	arguments of a call, take the slot.
*/
static void unpark_for(uint32_t i) {
	chip_insn_t *insn   = &code.insns[i];
	const char  *format = chip_opcodes[insn->op].format;
	for(int k = 0; format[k] && format[k] != 't' && nparked > 0; k++) {
		if(format[k] == 'r' && operand_use(insn, k) != USE_SLOT && is_parked(insn->arg[k])) {
			unpark_one(insn->arg[k], true);
		}
	}
	int64_t write = web_write(i);
	if(write >= 0 && nparked > 0 && !calls_chip(insn->op) && !calls_c(insn->op) && is_parked(write)) {
		unpark_one(write, false);
	}
}

/* result_in_slot: the call wrote its result to the slot of the web it writes (all but fmod, which returns it in %xmm0) */
static void after_call(uint32_t i, bool chip_call, bool result_in_slot) {
	int64_t write = web_write(i);
	for(int64_t w = 0; w < nwebs; w++) {
		if(allocated(w) && w == write && result_in_slot) {
			load_register(w);
		} else if(allocated(w) && w != write && is_live_after(i, w) && clobbered_by(w, chip_call)) {
			park(w);
		}
	}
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
	operands: what the previous instruction handed over, the register's
	machine register, or its slot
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

/* a source operand with r's value: an immediate, a register or memory; other constants and xmm registers go to 'scratch' */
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
	if(in_gpr(r)) {
		return gpr_of(r);
	}
	if(in_xmm(r)) {
		emit("movq %s, %s", xmm_of(r), scratch);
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
	if(in_xmm(r)) {
		return xmm_of(r);
	}
	if(in_gpr(r)) {
		emit("movq %s, %s", gpr_of(r), xmm);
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
		if(tag && given.place != HANDED_IMM) {
			store_number(given.place == HANDED_RAX ? "%rax" : "%xmm0", value, "%xmm0");
			return;
		}
		if(tag && given.imm == 0) {
			emit("xorps %%xmm0, %%xmm0");
			emit("movups %%xmm0, %s", value);
			return;
		}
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
	if(allocated(r) && !in_slot[r]) {
		/* only the machine register holds the value, and it is a number: webs read as slots keep them otherwise */
		if(!noref[r]) {
			chip_error("internal error: web %" PRId64 " is read as a slot without one", r);
		}
		const char *from = in_gpr(r) ? gpr_of(r) : xmm_of(r);
		if(tag) {
			store_number(from, value, "%xmm0");
		} else {
			emit(in_gpr(r) ? "movq %s, %s" : "movsd %s, %s", from, value);
		}
		return;
	}
	/* a number is copied with an 8-byte load, which gets its data from a store of the value even when the tag was stored apart */
	emit(noref[r] ? "movq %s, %%xmm0" : "movups %s, %%xmm0", value_of(r));
	emit("movups %%xmm0, %s", value);
}

/* the base register for an access to the object in register r: its own machine register, %rax if it was handed over there, else %rcx */
static const char *object_base(int64_t r) {
	if(given_in(r, HANDED_RAX)) {
		return "%rax";
	}
	if(in_gpr(r) && !is_given(r)) {
		return gpr_of(r);
	}
	load_int(r, "%rcx", "%ecx");
	return "%rcx";
}

/*
	results: handed to the next instruction the way it reads them, or
	written to register d: its machine register, and its slot unless the
	machine register alone holds it
*/

static void hand(place_t place, int64_t d, int64_t imm, const char *cc, bool ordered) {
	handing = (handed_t){ place, d, imm, cc, ordered };
}

/* d = the 64-bit number in general register 'from' */
static void define_int(int64_t d, const char *from) {
	if(in_gpr(d)) {
		if(strcmp(from, gpr_of(d)) != 0) {
			emit("movq %s, %s", from, gpr_of(d));
		}
	} else if(in_xmm(d)) {
		emit("movq %s, %s", from, xmm_of(d));
	}
	if(!allocated(d) || in_slot[d]) {
		store_to_slot(d, from);
	}
}

/* d = the float in xmm register 'from' */
static void define_float(int64_t d, const char *from) {
	if(in_xmm(d)) {
		if(strcmp(from, xmm_of(d)) != 0) {
			emit("movapd %s, %s", from, xmm_of(d));
		}
	} else if(in_gpr(d)) {
		emit("movq %s, %s", from, gpr_of(d));
	}
	if(!allocated(d) || in_slot[d]) {
		store_to_slot(d, from);
	}
}

/* d = the whole slot, value and tag, in %xmm0 */
static void define_slot(int64_t d) {
	if(!allocated(d) || in_slot[d]) {
		emit("movups %%xmm0, %s", value_of(d));
	}
	if(in_gpr(d)) {
		emit("movq %%xmm0, %s", gpr_of(d));
	} else if(in_xmm(d)) {
		emit("movapd %%xmm0, %s", xmm_of(d));
	}
}

static void int_result(int64_t d) {
	if(next_use >= 0) {
		hand(HANDED_RAX, d, 0, NULL, false);
		return;
	}
	define_int(d, "%rax");
}

static void float_result(int64_t d) {
	if(next_use >= 0) {
		hand(HANDED_XMM0, d, 0, NULL, false);
		return;
	}
	define_float(d, "%xmm0");
}

static void imm_result(int64_t d, int64_t imm) {
	if(next_use >= 0) {
		hand(HANDED_IMM, d, imm, NULL, false);
		return;
	}
	if(in_gpr(d)) {
		load_imm(imm, gpr_of(d), gpr32_of(d));
	} else if(in_xmm(d)) {
		if(imm == 0) {
			emit("xorpd %s, %s", xmm_of(d), xmm_of(d));
		} else {
			load_imm(imm, "%rax", "%eax");
			emit("movq %%rax, %s", xmm_of(d));
		}
	}
	if((!allocated(d) || in_slot[d]) && !int_regs[home[d]] && (imm == 0 || allocated(d))) {
		if(imm == 0) {
			emit("xorps %%xmm0, %%xmm0");
			emit("movups %%xmm0, %s", value_of(d));
		} else {
			store_number(in_gpr(d) ? gpr_of(d) : xmm_of(d), value_of(d), "%xmm0");
		}
	} else if(!allocated(d) || in_slot[d]) {
		store_imm(value_of(d), imm);
		clear_tag(d);
	}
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
			/* only the value, when the slot is not kept: the tag does not matter then */
			if(allocated(d) && !in_slot[d]) {
				if(in_gpr(d)) {
					emit("movq %s, %s", slot, gpr_of(d));
				} else {
					emit("movsd %s, %s", slot, xmm_of(d));
				}
			} else {
				emit("movups %s, %%xmm0", slot);
				define_slot(d);
			}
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

static bool is_memory(const char *operand) {
	return operand[0] != '%' && operand[0] != '$';
}

/* compares registers x and y and returns the condition for "x cc y" */
static const char *int_compare(int64_t x, int64_t y, const char *cc) {
	if(given_in(y, HANDED_IMM) && fits32(given.imm)) {
		int64_t imm = given.imm;
		emit("cmpq $%" PRId64 ", %s", imm, int_place(x, "%rax", "%eax"));
		return cc;
	}
	if(given_in(x, HANDED_IMM) && fits32(given.imm)) {
		int64_t imm = given.imm;
		emit("cmpq $%" PRId64 ", %s", imm, int_place(y, "%rax", "%eax"));
		return mirror(cc);
	}
	/* the handed over operand first, so the other one does not take its scratch register */
	const char *left;
	const char *right;
	if(is_given(y)) {
		right = int_place(y, "%rcx", "%ecx");
		left  = int_place(x, strcmp(right, "%rax") == 0 ? "%rdx" : "%rax", strcmp(right, "%rax") == 0 ? "%edx" : "%eax");
	} else {
		left  = int_place(x, "%rax", "%eax");
		right = int_place(y, strcmp(left, "%rcx") == 0 ? "%rdx" : "%rcx", strcmp(left, "%rcx") == 0 ? "%edx" : "%ecx");
	}
	if(is_memory(left) && is_memory(right)) {
		emit("movq %s, %%rax", left);
		left = "%rax";
	}
	emit("cmpq %s, %s", right, left);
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

/* d's own general register, when the result goes there and not to the next instruction */
static bool result_in_gpr(int64_t d) {
	return next_use < 0 && in_gpr(d);
}

/* after computing a result in d's general register: a register that can hold references keeps its slot up to date */
static void wrote_gpr(int64_t d) {
	if(in_slot[d]) {
		store_to_slot(d, gpr_of(d));
	}
}

static void wrote_xmm(int64_t d) {
	if(in_slot[d]) {
		store_to_slot(d, xmm_of(d));
	}
}

static void int_binary(opcode_t op, int64_t d, int64_t x, int64_t y) {
	const char *name = op == OP_ADD ? "addq" : op == OP_SUB ? "subq" : op == OP_AND ? "andq" :
	                   op == OP_OR ? "orq" : op == OP_XOR ? "xorq" : "imulq";

	/* d = x op y computed in d's register, unless y is there: then only + * & | ^, which commute */
	if(result_in_gpr(d) && !(in_gpr(y) && location[y] == location[d] && !is_given(y))) {
		const char *to = gpr_of(d);
		if(op == OP_MUL && given_in(y, HANDED_IMM) && fits32(given.imm)) {
			int64_t imm = given.imm;
			emit("imulq $%" PRId64 ", %s, %s", imm, int_place(x, "%rcx", "%ecx"), to);
		} else if(op == OP_MUL && given_in(x, HANDED_IMM) && fits32(given.imm)) {
			int64_t imm = given.imm;
			emit("imulq $%" PRId64 ", %s, %s", imm, int_place(y, "%rcx", "%ecx"), to);
		} else {
			const char *right = int_source(y, "%rcx");
			const char *left  = int_place(x, strcmp(right, "%rcx") == 0 ? "%rdx" : "%rcx", strcmp(right, "%rcx") == 0 ? "%edx" : "%ecx");
			if(strcmp(left, to) != 0) {
				emit("movq %s, %s", left, to);
			}
			emit("%s %s, %s", name, right, to);
		}
		wrote_gpr(d);
		return;
	}
	if(result_in_gpr(d) && op != OP_SUB) {
		/* y is in d's register: d = d op x */
		emit("%s %s, %s", name, int_source(x, "%rcx"), gpr_of(d));
		wrote_gpr(d);
		return;
	}

	if(op == OP_MUL && given_in(y, HANDED_IMM) && fits32(given.imm)) {
		int64_t imm = given.imm;
		emit("imulq $%" PRId64 ", %s, %%rax", imm, int_place(x, "%rcx", "%ecx"));
	} else if(op == OP_MUL && given_in(x, HANDED_IMM) && fits32(given.imm)) {
		int64_t imm = given.imm;
		emit("imulq $%" PRId64 ", %s, %%rax", imm, int_place(y, "%rcx", "%ecx"));
	} else if(given_in(y, HANDED_RAX) && op == OP_SUB) {
		/* x - y is -y + x */
		emit("negq %%rax");
		emit("addq %s, %%rax", int_place(x, "%rcx", "%ecx"));
	} else if(given_in(y, HANDED_RAX)) {
		emit("%s %s, %%rax", name, int_place(x, "%rcx", "%ecx"));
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
	if(d == x && next_use < 0 && !is_given(x) && !in_xmm(d)) {
		if(in_gpr(d)) {
			if(!nothing) {
				immediate_operation(op, imm, gpr_of(d));
			}
			wrote_gpr(d);
			return;
		}
		if(!nothing) {
			immediate_operation(op, imm, value_of(d));
		}
		clear_tag(d);
		return;
	}
	if(result_in_gpr(d)) {
		const char *to = gpr_of(d);
		if(op == OP_ADDI && in_gpr(x) && !is_given(x)) {
			emit("leaq %" PRId64 "(%s), %s", imm, gpr_of(x), to);
		} else {
			load_int(x, to, gpr32_of(d));
			if(op == OP_ANDI && imm >= 0 && imm <= UINT32_MAX) {
				/* a 32-bit and clears the upper half too */
				emit("andl $%" PRId64 ", %s", imm, gpr32_of(d));
			} else if(!nothing) {
				immediate_operation(op, imm, to);
			}
		}
		wrote_gpr(d);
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
		before_call(current_insn, false);
		if(given_in_xmm0(y)) {
			emit("movapd %%xmm0, %%xmm1");
			load_float(x, "%xmm0");
		} else {
			load_float(x, "%xmm0");
			load_float(y, "%xmm1");
		}
		emit("call chip_rt_fmod");
		after_call(current_insn, false, false);
	} else if(next_use < 0 && in_xmm(d) && !(in_xmm(y) && location[y] == location[d] && !is_given(y))) {
		/* in d's own register */
		const char *to    = xmm_of(d);
		const char *right = float_source(y, "%xmm1");
		const char *left  = float_source(x, strcmp(right, "%xmm1") == 0 ? "%xmm0" : "%xmm1");
		if(strcmp(left, to) != 0) {
			emit(left[0] == '%' ? "movapd %s, %s" : "movsd %s, %s", left, to);
		}
		emit("%s %s, %s", name, right, to);
		wrote_xmm(d);
		return;
	} else if(next_use < 0 && in_xmm(d) && (op == OP_FADD || op == OP_FMUL)) {
		/* y is in d's register and the operation commutes */
		emit("%s %s, %s", name, float_source(x, "%xmm1"), xmm_of(d));
		wrote_xmm(d);
		return;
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
	/* the register side of ucomisd is an xmm register the value already is in, when there is one */
	if(op == OP_FEQ) {
		if(given_in_xmm0(y)) {
			emit("ucomisd %s, %%xmm0", float_source(x, "%xmm1"));
		} else if(in_xmm(x) && !is_given(x)) {
			emit("ucomisd %s, %s", float_source(y, "%xmm1"), xmm_of(x));
		} else if(in_xmm(y) && !is_given(y)) {
			emit("ucomisd %s, %s", float_source(x, "%xmm1"), xmm_of(y));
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
	} else if(in_xmm(y) && !is_given(y)) {
		emit("ucomisd %s, %s", float_source(x, "%xmm1"), xmm_of(y));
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
	} else {
		const char *value = int_place(r, "%rax", "%eax");
		if(is_memory(value)) {
			emit("cmpq $0, %s", value);
		} else {
			emit("testq %s, %s", value, value);
		}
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

/* a constant index becomes part of the displacement */
static bool constant_index(int64_t index) {
	return given_in(index, HANDED_IMM) && given.imm >= 0 && given.imm < (1 << 26);
}

/*
	The array and the index of an access, checked: the array in its own
	register or %rax, the index in its own register or %rcx, or a
	constant. An index is out of bounds when it is not below the length,
	compared unsigned, so negative ones are too. The failure path has
	them in %rax and %rcx, as chip_rt_bounds_trap wants them.
*/
static const char *access_base;
static const char *access_index;     /* NULL for a constant index */
static int64_t     access_constant;

static void array_operands(int64_t array, int64_t index) {
	access_index = NULL;
	if(constant_index(index)) {
		access_constant = given.imm;
	} else if(in_gpr(index) && !is_given(index)) {
		access_index = gpr_of(index);
	} else {
		if(given_in(index, HANDED_RAX)) {
			emit("movq %%rax, %%rcx");
		} else {
			load_int(index, "%rcx", "%ecx");
		}
		access_index = "%rcx";
	}
	if(in_gpr(array) && !is_given(array)) {
		access_base = gpr_of(array);
	} else {
		load_int(array, "%rax", "%eax");
		access_base = "%rax";
	}

	if(access_index) {
		emit("cmpq %d(%s), %s", RT_OBJ_COUNT, access_base, access_index);
	} else {
		emit("cmpq $%" PRId64 ", %d(%s)", access_constant, RT_OBJ_COUNT, access_base);
	}
	const char *fail = access_index ? "jae" : "jbe";
	if(access_index && strcmp(access_base, "%rax") == 0 && strcmp(access_index, "%rcx") == 0) {
		emit("%s .Lbounds%u", fail, current);
		uses_bounds = true;
		return;
	}
	bounds_sites = xrealloc(bounds_sites, sizeof(bounds_site_t) * (nbounds_sites + 1));
	bounds_site_t *site = &bounds_sites[nbounds_sites];
	snprintf(site->base, sizeof(site->base), "%s", access_base);
	snprintf(site->index, sizeof(site->index), "%s", access_index ? access_index : "");
	site->constant = access_constant;
	emit("%s .Lbounds%u_%u", fail, current, nbounds_sites++);
}

/* the element: a byte, or a slot plus 'extra' bytes; slot indexes are scaled in %rcx */
static const char *element(int64_t size, int64_t extra) {
	if(!access_index) {
		return text("%" PRId64 "(%s)", RT_OBJ_DATA + access_constant * size + extra, access_base);
	}
	if(size == 1) {
		return text("%" PRId64 "(%s,%s)", RT_OBJ_DATA + extra, access_base, access_index);
	}
	return text("%" PRId64 "(%s,%%rcx,8)", RT_OBJ_DATA + extra, access_base);
}

/* for slot arrays: twice the index in %rcx, which addressing scales by 8 */
static void scale_index(void) {
	if(access_index) {
		emit("leaq (%s,%s), %%rcx", access_index, access_index);
	}
}

static void call(int64_t base, const char *target) {
	emit("pushq %%rbx");
	if(base != 0) {
		emit("leaq %" PRId64 "(%%rbx), %%rbx", base * RT_SLOT_SIZE);
	}
	emit("call %s", target);
	emit("popq %%rbx");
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
			if(a == b && !is_given(b)) {
				break;
			}
			if(allocated(a) && !in_slot[a]) {
				/* only its machine register changes */
				if(in_gpr(a)) {
					load_int(b, gpr_of(a), gpr32_of(a));
				} else {
					load_float(b, xmm_of(a));
				}
				break;
			}
			copy_to(b, value_of(a), int_regs[home[a]] ? NULL : tag_of(a));
			if(in_gpr(a)) {
				load_int(b, gpr_of(a), gpr32_of(a));
			} else if(in_xmm(a)) {
				load_float(b, xmm_of(a));
			}
		break;
		case OP_LDSTR:
			before_call(current_insn, false);
			emit("movl $.Lstr%" PRId64 ", %%edi", b);
			emit("leaq %s, %%rsi", value_of(a));
			emit("call chip_rt_ldc");
			after_call(current_insn, false, true);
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
			if(a == b && next_use < 0 && !is_given(b) && in_gpr(a)) {
				emit("negq %s", gpr_of(a));
				wrote_gpr(a);
				break;
			}
			if(a == b && next_use < 0 && !is_given(b) && !allocated(a)) {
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
			before_call(current_insn, true);
			call(a, text("chip_m%" PRId64, b));
			after_call(current_insn, true, true);
		break;
		case OP_CALLVIRT: {
			/* the vtable of the object's class; a null object faults reading its class */
			before_call(current_insn, true);
			emit("movq %s, %%rax", slot_value(a));
			emit("movl %d(%%rax), %%eax", RT_OBJ_CLASS);
			emit("movq .Lvtables(,%%rax,8), %%rax");
			call(a, text("*%u(%%rax)", program->methods[b].vslot * 8));
			after_call(current_insn, true, true);
			uses_vtables = true;
		}
		break;
		case OP_SYSCALL:
			before_call(current_insn, false);
			emit("leaq %s, %%rdi", slot_value(a));
			switch(b) {
#define DEFINE_SYSCALL(number, name, argc, function) case number: emit("call chip_sys_" #function); break;
				CHIP_SYSCALLS
#undef DEFINE_SYSCALL
			}
			after_call(current_insn, false, true);
		break;
		case OP_RET:
			/* register 0's slot takes the result, unless it holds it already */
			if(home[a] != 0 || is_given(a) || (allocated(a) && !in_slot[a])) {
				copy_to(a, slot_value(0), slot_tag(0));
			}
			emit("ret");
		break;

		case OP_NEW:
			before_call(current_insn, false);
			load_imm(program->classes[b].nfields, "%rdi", "%edi");
			load_imm(b, "%rsi", "%esi");
			emit("leaq %s, %%rdx", value_of(a));
			emit("call chip_rt_new");
			after_call(current_insn, false, true);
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
			before_call(current_insn, false);
			load_int(b, "%rdi", "%edi");
			load_imm(c, "%rsi", "%esi");
			emit("leaq %s, %%rdx", value_of(a));
			emit("call chip_rt_newarray");
			after_call(current_insn, false, true);
		break;
		case OP_ALOAD:
		case OP_BALOAD: {
			int64_t size = op == OP_BALOAD ? 1 : RT_SLOT_SIZE;
			array_operands(b, c);
			if(op == OP_ALOAD) {
				scale_index();
			}
			const char *at = element(size, 0);
			if(op == OP_BALOAD && result_in_gpr(a)) {
				emit("movzbl %s, %s", at, gpr32_of(a));
				wrote_gpr(a);
			} else if(op == OP_BALOAD) {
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
			scale_index();
			const char *value = element(RT_SLOT_SIZE, 0);
			const char *tag   = element(RT_SLOT_SIZE, RT_SLOT_TAG);
			if(given_in(a, HANDED_SLOT)) {
				emit("movups %%xmm0, %s", value);
			} else if(given_in(a, HANDED_XMM0) || given_in(a, HANDED_RAX)) {
				store_number(given.place == HANDED_RAX ? "%rdx" : "%xmm0", value, "%xmm0");
			} else if(given_in(a, HANDED_IMM) && given.imm == 0) {
				emit("xorps %%xmm0, %%xmm0");
				emit("movups %%xmm0, %s", value);
			} else if(is_given(a)) {
				store_imm(value, given.imm);
				emit("movb $0, %s", tag);
			} else if(allocated(a) && !in_slot[a]) {
				store_number(in_gpr(a) ? gpr_of(a) : xmm_of(a), value, "%xmm0");
			} else {
				emit(noref[a] ? "movq %s, %%xmm0" : "movups %s, %%xmm0", value_of(a));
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
				emit("movb $%d, %s", (int)(int8_t)(byte & 0xff), element(1, 0));
			} else {
				emit("movb %%dl, %s", element(1, 0));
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
static void describe(uint32_t i) {
	chip_insn_t *insn   = &code.insns[i];
	const char  *format = chip_opcodes[insn->op].format;
	fprintf(out, "\t# %04x %s", insn->addr, chip_opcodes[insn->op].mnemonic);
	for(int n = 0; format[n]; n++) {
		fputs(n ? ", " : " ", out);
		switch(format[n]) {
			case 'd': case 'r': case 'b': fprintf(out, "r%" PRId64, original[i][n]); break;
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
	uses_bounds   = false;
	uses_null     = false;
	ncast_sites   = 0;
	nbounds_sites = 0;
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

	uint32_t most = 0;
	for(uint32_t i = 0; i < code.count; i++) {
		most = code.insns[i].ntable > most ? code.insns[i].ntable : most;
	}
	scratch_reads = xrealloc(scratch_reads, sizeof(int64_t) * (CHIP_MAX_OPERANDS + method->nregs + 1));
	scratch_next  = xrealloc(scratch_next, sizeof(int64_t) * (most + 3));

	/* tags are per slot, so int_regs looks at registers before they become webs */
	bool references = find_int_registers();
	find_webs();
	words = (size_t)(nwebs + 63) / 64;
	find_live_registers();
	allocate_registers();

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
	/* the parameters that have machine registers, from the slots the caller wrote */
	for(uint32_t r = 0; r < method->nparams; r++) {
		if(allocated(param_web[r])) {
			load_register(param_web[r]);
		}
	}

	parked_location = xrealloc(parked_location, sizeof(int) * (nwebs + 1));
	parked          = xrealloc(parked, sizeof(int64_t) * (nwebs + 1));
	nparked         = 0;

	given.place = HANDED_NONE;
	for(uint32_t i = 0; i < code.count; i++) {
		chip_insn_t *insn = &code.insns[i];
		if(targeted[i]) {
			/* the path that falls through to a label loads the parked webs; the others did before they jumped */
			unpark(i > 0 ? live + words * (i - 1) : NULL, -1);
			fprintf(out, "%s:\n", label_of((int32_t)i));
		}
		describe(i);
		if(insn->op == OP_J || insn->op == OP_SWITCH || insn->target >= 0) {
			unpark(live + words * i, i);
		} else if(nparked > 0) {
			unpark_for(i);
		}

		current_insn  = i;
		next_use      = hand_over(i);
		handing.place = HANDED_NONE;
		compile_insn(insn);
		given = handing;
		if(insn->op == OP_RET) {
			unpark(NULL, -1);
		}
	}

	/* out of line failure paths, the return address tells the runtime which method failed */
	if(uses_bounds) {
		fprintf(out, ".Lbounds%u:\n", m);
		emit("call chip_rt_bounds_trap");
	}
	for(uint32_t k = 0; k < nbounds_sites; k++) {
		bounds_site_t *site = &bounds_sites[k];
		fprintf(out, ".Lbounds%u_%u:\n", m, k);
		if(strcmp(site->base, "%rax") != 0) {
			emit("movq %s, %%rax", site->base);
		}
		if(site->index[0] == '\0') {
			emit("movl $%" PRId64 ", %%ecx", site->constant);
		} else if(strcmp(site->index, "%rcx") != 0) {
			emit("movq %s, %%rcx", site->index);
		}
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
	/* argc and argv arrive in %edi and %rsi and go on to the runtime; Chip methods use the registers C preserves */
	emit("pushq %%rbx");
	emit("pushq %%rbp");
	emit("pushq %%r12");
	emit("pushq %%r13");
	emit("pushq %%r14");
	emit("pushq %%r15");
	emit("subq $8, %%rsp");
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
	emit("addq $8, %%rsp");
	emit("popq %%r15");
	emit("popq %%r14");
	emit("popq %%r13");
	emit("popq %%r12");
	emit("popq %%rbp");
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
