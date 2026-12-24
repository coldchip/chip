/*
	chip-native: compiles Chip bytecode to an x86-64 Linux executable.

	Every method becomes one assembly function. The bytecode verifier
	proves that the operand stack has a fixed depth at each instruction,
	so every stack entry has a fixed home in the frame:

	    %rbx                      frame base + 128, so 16 slots are reachable
	                              with one byte displacements
	    16*i - 128(%rbx)          local i: 'this', parameters, locals
	    16*(nlocals+d) - 128(%rbx) operand stack entry d

	A slot is 16 bytes, the value then the reference tag, the same layout
	the interpreter uses, so both share the runtime and garbage collector
	(runtime.c). A call saves %rbx, moves it up to the first argument,
	which becomes the callee's 'this', and the callee leaves its result
	there:

	    pushq %rbx; leaq frame(%rbx), %rbx; call chip_mN; popq %rbx

	The push keeps %rsp 16-byte aligned inside every method, as calls into
	the C runtime require, so methods need no prologue for alignment.

	Stack entries are written to memory lazily. While compiling a basic
	block the compiler tracks a virtual stack whose entries are either in
	their home slot, a constant, a copy of a local, the value in %rax, or a
	comparison result in the flags. "load x; push 1; add; store x" becomes
	"movq x, %rax; addq $1, %rax; movq %rax, x". Entries are written home at
	the end of a basic block and before anything that can run the garbage
	collector, which scans the slots in memory.

	Null references, division by zero and stack overflow are not tested by
	the generated code; the resulting hardware faults are turned into Chip
	runtime errors by runtime_native.c. Like a C compiler, chip-native
	trusts that its input was produced by 'chip compile': it does not check
	types again the way the interpreter does.

	The assembly is written in AT&T syntax and handed to cc, which
	assembles it and links it with libchiprt.a.
*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <unistd.h>
#include <spawn.h>
#include <sys/wait.h>
#include "chip.h"
#include "bytecode.h"
#include "runtime.h"

extern char **environ;

#define BIAS 128

typedef enum {
	V_MEM,      /* in its home slot */
	V_IMM,      /* integer or float bits, tag 0 */
	V_LOCAL,    /* a copy of local 'local', value and tag */
	V_RAX,      /* value in %rax, tag 0 */
	V_FLAGS     /* comparison result in the flags, true when 'cc' holds */
} vkind_t;

typedef struct ventry_t {
	vkind_t      kind;
	int64_t      imm;
	uint32_t     local;
	const char  *cc;
} ventry_t;

static FILE           *out;
static chip_program_t *program;
static bool            debug_names;   /* -g: method names for runtime error messages */

static uint32_t        current;       /* method being compiled */
static uint32_t        nlocals;
static bool            uses_bounds;   /* needs the bounds failure stub */
static bool            uses_null;     /* needs the null failure stub */
static uint32_t       *cast_sites;    /* class of each checkcast in the method, for its failure stub */
static uint32_t        ncast_sites;
static bool            uses_vtables;  /* the program makes virtual calls */
static bool            uses_casts;    /* the program has checkcasts, which name classes in errors */

static ventry_t       *vstack;
static int32_t         vdepth;

/*
	int_locals[i]: local i only ever holds integers, so its tag is always
	the 0 written by the prologue and integer stores to it skip the tag.
*/
static bool           *int_locals;

static void emit(const char *format, ...) __attribute__((format(printf, 1, 2)));

static void emit(const char *format, ...) {
	va_list args;
	fputc('\t', out);
	va_start(args, format);
	vfprintf(out, format, args);
	va_end(args);
	fputc('\n', out);
}

/* operand strings live in rotating buffers, enough for one instruction's operands */
static char *operand_buffer(void) {
	static char buffers[8][40];
	static int  next_buffer;
	return buffers[next_buffer++ & 7];
}

/* "off(%rbx)" for a local, a stack entry, or their tags */
static const char *rbx(int64_t offset) {
	char *buffer = operand_buffer();
	snprintf(buffer, 40, offset ? "%" PRId64 "(%%rbx)" : "(%%rbx)", offset);
	return buffer;
}

static int64_t local_offset(int64_t i) { return i * RT_SLOT_SIZE - BIAS; }
static int64_t stack_offset(int64_t d) { return ((int64_t)nlocals + d) * RT_SLOT_SIZE - BIAS; }

static const char *local_value(int64_t i) { return rbx(local_offset(i)); }
static const char *local_tag(int64_t i)   { return rbx(local_offset(i) + RT_SLOT_TAG); }
static const char *stack_value(int64_t d) { return rbx(stack_offset(d)); }
static const char *stack_tag(int64_t d)   { return rbx(stack_offset(d) + RT_SLOT_TAG); }

static bool fits32(int64_t value) {
	return value >= INT32_MIN && value <= INT32_MAX;
}

/* shortest way to put a constant in a register */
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

/* writes a value with tag 0 to a slot given by its value and tag operands */
static void store_int(const char *value, const char *tag, const char *from) {
	emit("movq %s, %s", from, value);
	emit("movb $0, %s", tag);
}

static void store_imm(const char *value, const char *tag, int64_t imm) {
	if(fits32(imm)) {
		emit("movq $%" PRId64 ", %s", imm, value);
	} else {
		emit("movabsq $%" PRId64 ", %%rcx", imm);
		emit("movq %%rcx, %s", value);
	}
	emit("movb $0, %s", tag);
}

static void copy_slot(const char *from, const char *to) {
	emit("movups %s, %%xmm0", from);
	emit("movups %%xmm0, %s", to);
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

/*
	virtual stack
*/

static void vpush(vkind_t kind, int64_t imm, uint32_t local, const char *cc) {
	vstack[vdepth].kind  = kind;
	vstack[vdepth].imm   = imm;
	vstack[vdepth].local = local;
	vstack[vdepth].cc    = cc;
	vdepth++;
}

static ventry_t vpop(void) {
	return vstack[--vdepth];
}

/* turns a flags entry into a 0/1 value in %rax */
static void flags_to_rax(ventry_t *e) {
	if(e->kind == V_FLAGS) {
		emit("set%s %%al", e->cc);
		emit("movzbl %%al, %%eax");
		e->kind = V_RAX;
	}
}

/* writes entry d to its home slot */
static void materialize(int32_t d) {
	ventry_t *e = &vstack[d];

	switch(e->kind) {
		case V_MEM:
		return;
		case V_IMM:
			store_imm(stack_value(d), stack_tag(d), e->imm);
		break;
		case V_LOCAL:
			copy_slot(local_value(e->local), stack_value(d));
		break;
		case V_FLAGS:
			flags_to_rax(e);
			store_int(stack_value(d), stack_tag(d), "%rax");
		break;
		case V_RAX:
			store_int(stack_value(d), stack_tag(d), "%rax");
		break;
	}
	e->kind = V_MEM;
}

static void flush(void) {
	for(int32_t d = 0; d < vdepth; d++) {
		materialize(d);
	}
}

/* frees %rax and the flags for the next instruction */
static void spill_registers(void) {
	for(int32_t d = 0; d < vdepth; d++) {
		if(vstack[d].kind == V_RAX || vstack[d].kind == V_FLAGS) {
			materialize(d);
		}
	}
}

/* entries that still refer to local i must be written before local i changes */
static void detach_local(uint32_t i) {
	for(int32_t d = 0; d < vdepth; d++) {
		if(vstack[d].kind == V_LOCAL && vstack[d].local == i) {
			materialize(d);
		}
	}
}

/*
	operands; an entry popped at depth d had its home at stack_value(d)
*/

/* an operand naming the 64-bit value: a constant, memory or %rax */
static const char *source(ventry_t *e, int32_t d, const char *scratch) {
	switch(e->kind) {
		case V_IMM:
			if(fits32(e->imm)) {
				char *immediate = operand_buffer();
				snprintf(immediate, 40, "$%" PRId64, e->imm);
				return immediate;
			}
			emit("movabsq $%" PRId64 ", %s", e->imm, scratch);
			return scratch;
		case V_LOCAL:
			return local_value(e->local);
		case V_MEM:
			return stack_value(d);
		default:
			flags_to_rax(e);
			return "%rax";
	}
}

/* a register or memory operand, never a constant */
static const char *place(ventry_t *e, int32_t d, const char *scratch64, const char *scratch32) {
	if(e->kind == V_IMM) {
		load_imm(e->imm, scratch64, scratch32);
		return scratch64;
	}
	return source(e, d, scratch64);
}

static void load(ventry_t *e, int32_t d, const char *reg64, const char *reg32) {
	if(e->kind == V_IMM) {
		load_imm(e->imm, reg64, reg32);
		return;
	}
	const char *from = source(e, d, reg64);
	if(strcmp(from, reg64) != 0) {
		emit("movq %s, %s", from, reg64);
	}
}

/* writes an entry to a slot given by value and tag operands (memory); tag NULL leaves the tag alone */
static void store_entry(ventry_t *e, int32_t d, const char *value, const char *tag) {
	switch(e->kind) {
		case V_IMM:
			if(fits32(e->imm)) {
				emit("movq $%" PRId64 ", %s", e->imm, value);
			} else {
				emit("movabsq $%" PRId64 ", %%rcx", e->imm);
				emit("movq %%rcx, %s", value);
			}
		break;
		case V_LOCAL:
		case V_MEM:
			copy_slot(source(e, d, "%rcx"), value);
			return;
		default:
			flags_to_rax(e);
			emit("movq %%rax, %s", value);
		break;
	}
	if(tag) {
		emit("movb $0, %s", tag);
	}
}

static void store_local(ventry_t *e, int32_t d, uint32_t i) {
	store_entry(e, d, local_value(i), int_locals[i] ? NULL : local_tag(i));
}

static void load_double(ventry_t *e, int32_t d, const char *xmm) {
	switch(e->kind) {
		case V_IMM:
			load_imm(e->imm, "%rcx", "%ecx");
			emit("movq %%rcx, %s", xmm);
		break;
		case V_LOCAL:
		case V_MEM:
			emit("movsd %s, %s", source(e, d, "%rcx"), xmm);
		break;
		default:
			flags_to_rax(e);
			emit("movq %%rax, %s", xmm);
		break;
	}
}

/* operand for the second input of a float instruction: memory, or loaded into xmm1 */
static const char *double_source(ventry_t *e, int32_t d) {
	if(e->kind == V_LOCAL || e->kind == V_MEM) {
		return source(e, d, "%rcx");
	}
	load_double(e, d, "%xmm1");
	return "%xmm1";
}

/*
	constant folding, with the same results as the generated code
*/

static double as_double(int64_t bits) {
	double value;
	memcpy(&value, &bits, sizeof(value));
	return value;
}

static int64_t as_bits(double value) {
	int64_t bits;
	memcpy(&bits, &value, sizeof(bits));
	return bits;
}

static int64_t f2i(double value) {
	if(value >= -9223372036854775808.0 && value < 9223372036854775808.0) {
		return (int64_t)value;
	}
	return INT64_MIN;
}

static bool fold(opcode_t op, int64_t a, int64_t b, int64_t *result) {
	uint64_t ua = (uint64_t)a, ub = (uint64_t)b;
	double   fa = as_double(a), fb = as_double(b);

	switch(op) {
		case OP_ADD: *result = (int64_t)(ua + ub); return true;
		case OP_SUB: *result = (int64_t)(ua - ub); return true;
		case OP_MUL: *result = (int64_t)(ua * ub); return true;
		case OP_AND: *result = a & b; return true;
		case OP_OR:  *result = a | b; return true;
		case OP_XOR: *result = a ^ b; return true;
		case OP_SHL: *result = (int64_t)(ua << (b & 63)); return true;
		case OP_SHR: *result = a >> (b & 63); return true;
		case OP_DIV:
		case OP_MOD:
			if(b == 0) {
				return false;   /* leave the fault to run time */
			}
			if(b == -1) {
				*result = op == OP_DIV ? (int64_t)(0 - ua) : 0;
			} else {
				*result = op == OP_DIV ? a / b : a % b;
			}
			return true;
		case OP_EQ:  *result = a == b; return true;
		case OP_NE:  *result = a != b; return true;
		case OP_LT:  *result = a <  b; return true;
		case OP_LE:  *result = a <= b; return true;
		case OP_GT:  *result = a >  b; return true;
		case OP_GE:  *result = a >= b; return true;
		case OP_FADD: *result = as_bits(fa + fb); return true;
		case OP_FSUB: *result = as_bits(fa - fb); return true;
		case OP_FMUL: *result = as_bits(fa * fb); return true;
		case OP_FDIV: *result = as_bits(fa / fb); return true;
		case OP_FMOD: *result = as_bits(fmod(fa, fb)); return true;
		case OP_FEQ:  *result = fa == fb; return true;
		case OP_FNE:  *result = fa != fb; return true;
		case OP_FLT:  *result = fa <  fb; return true;
		case OP_FLE:  *result = fa <= fb; return true;
		case OP_FGT:  *result = fa >  fb; return true;
		case OP_FGE:  *result = fa >= fb; return true;
		default:      return false;
	}
}

static bool fold_unary(opcode_t op, int64_t a, int64_t *result) {
	switch(op) {
		case OP_NEG:  *result = (int64_t)(0 - (uint64_t)a); return true;
		case OP_NOT:  *result = ~a; return true;
		case OP_FNEG: *result = (int64_t)((uint64_t)a ^ (UINT64_C(1) << 63)); return true;
		case OP_I2F:  *result = as_bits((double)a); return true;
		case OP_F2I:  *result = f2i(as_double(a)); return true;
		case OP_I2C:  *result = a & 0xff; return true;
		case OP_R2I:  *result = a; return true;
		default:      return false;
	}
}

/*
	instructions
*/

static void int_binary(opcode_t op) {
	ventry_t b = vpop();
	ventry_t a = vpop();
	int32_t  d = vdepth;   /* a's home, b's is d + 1 */
	int64_t  folded;

	if(a.kind == V_IMM && b.kind == V_IMM && fold(op, a.imm, b.imm, &folded)) {
		vpush(V_IMM, folded, 0, NULL);
		return;
	}

	const char *name = op == OP_ADD ? "addq" : op == OP_SUB ? "subq" : op == OP_AND ? "andq" :
	                   op == OP_OR ? "orq" : op == OP_XOR ? "xorq" : "imulq";
	bool commutative = op != OP_SUB;

	spill_registers();
	flags_to_rax(&a);
	flags_to_rax(&b);

	if(a.kind == V_RAX) {
		emit("%s %s, %%rax", name, source(&b, d + 1, "%rcx"));
	} else if(b.kind == V_RAX && commutative) {
		emit("%s %s, %%rax", name, source(&a, d, "%rcx"));
	} else if(b.kind == V_RAX) {
		emit("negq %%rax");
		emit("addq %s, %%rax", source(&a, d, "%rcx"));
	} else if(op == OP_MUL && b.kind == V_IMM && fits32(b.imm) && a.kind != V_IMM) {
		emit("imulq $%" PRId64 ", %s, %%rax", b.imm, source(&a, d, "%rcx"));
	} else {
		load(&a, d, "%rax", "%eax");
		emit("%s %s, %%rax", name, source(&b, d + 1, "%rcx"));
	}

	vpush(V_RAX, 0, 0, NULL);
}

static void int_shift(opcode_t op) {
	ventry_t b = vpop();
	ventry_t a = vpop();
	int32_t  d = vdepth;
	int64_t  folded;
	const char *name = op == OP_SHL ? "salq" : "sarq";

	if(a.kind == V_IMM && b.kind == V_IMM && fold(op, a.imm, b.imm, &folded)) {
		vpush(V_IMM, folded, 0, NULL);
		return;
	}

	spill_registers();
	flags_to_rax(&a);
	flags_to_rax(&b);

	if(b.kind == V_IMM) {
		load(&a, d, "%rax", "%eax");
		emit("%s $%d, %%rax", name, (int)(b.imm & 63));
	} else {
		/* the count goes to %cl, the CPU masks it to 6 bits like the language */
		load(&b, d + 1, "%rcx", "%ecx");
		load(&a, d, "%rax", "%eax");
		emit("%s %%cl, %%rax", name);
	}
	vpush(V_RAX, 0, 0, NULL);
}

static void int_divide(opcode_t op) {
	ventry_t b = vpop();
	ventry_t a = vpop();
	int32_t  d = vdepth;
	int64_t  folded;

	if(a.kind == V_IMM && b.kind == V_IMM && fold(op, a.imm, b.imm, &folded)) {
		vpush(V_IMM, folded, 0, NULL);
		return;
	}

	spill_registers();
	flags_to_rax(&a);
	flags_to_rax(&b);

	/* always idivq %rcx: runtime_native.c recognizes it when INT64_MIN / -1 traps */
	load(&b, d + 1, "%rcx", "%ecx");
	load(&a, d, "%rax", "%eax");
	emit("cqto");
	emit("idivq %%rcx");
	if(op == OP_MOD) {
		emit("movq %%rdx, %%rax");
	}
	vpush(V_RAX, 0, 0, NULL);
}

static void int_compare(opcode_t op) {
	static const char *conditions[]         = { "e", "ne", "l", "le", "g", "ge" };
	static const char *swapped_conditions[] = { "e", "ne", "g", "ge", "l", "le" };

	ventry_t b = vpop();
	ventry_t a = vpop();
	int32_t  d = vdepth;
	int      c = op - OP_EQ;
	int64_t  folded;

	if(a.kind == V_IMM && b.kind == V_IMM && fold(op, a.imm, b.imm, &folded)) {
		vpush(V_IMM, folded, 0, NULL);
		return;
	}

	spill_registers();
	flags_to_rax(&a);
	flags_to_rax(&b);

	if(a.kind == V_IMM && fits32(a.imm)) {
		/* cmp needs the constant second: test b against a with the condition mirrored */
		emit("cmpq $%" PRId64 ", %s", a.imm, place(&b, d + 1, "%rcx", "%ecx"));
		vpush(V_FLAGS, 0, 0, swapped_conditions[c]);
		return;
	}

	const char *left = place(&a, d, "%rdx", "%edx");
	const char *right;

	if(left[0] != '%' && b.kind != V_RAX && b.kind != V_IMM) {
		/* memory to memory: load the left side */
		emit("movq %s, %%rdx", left);
		left = "%rdx";
	}
	right = source(&b, d + 1, "%rcx");

	emit("cmpq %s, %s", right, left);
	vpush(V_FLAGS, 0, 0, conditions[c]);
}

static void float_binary(opcode_t op) {
	ventry_t b = vpop();
	ventry_t a = vpop();
	int32_t  d = vdepth;
	int64_t  folded;

	if(a.kind == V_IMM && b.kind == V_IMM && fold(op, a.imm, b.imm, &folded)) {
		vpush(V_IMM, folded, 0, NULL);
		return;
	}

	spill_registers();
	flags_to_rax(&a);
	flags_to_rax(&b);

	load_double(&a, d, "%xmm0");
	if(op == OP_FMOD) {
		load_double(&b, d + 1, "%xmm1");
		emit("call chip_rt_fmod");
	} else {
		const char *name = op == OP_FADD ? "addsd" : op == OP_FSUB ? "subsd" : op == OP_FMUL ? "mulsd" : "divsd";
		emit("%s %s, %%xmm0", name, double_source(&b, d + 1));
	}
	emit("movq %%xmm0, %%rax");
	vpush(V_RAX, 0, 0, NULL);
}

/*
	ucomisd sets CF and ZF like an unsigned compare and also PF when either
	side is NaN. a < b is tested as b > a, so NaN gives false without a PF
	test; == and != do need PF and are computed into %rax.
*/
static void float_compare(opcode_t op) {
	ventry_t b = vpop();
	ventry_t a = vpop();
	int32_t  d = vdepth;
	int64_t  folded;

	if(a.kind == V_IMM && b.kind == V_IMM && fold(op, a.imm, b.imm, &folded)) {
		vpush(V_IMM, folded, 0, NULL);
		return;
	}

	spill_registers();
	flags_to_rax(&a);
	flags_to_rax(&b);

	if(op == OP_FLT || op == OP_FLE) {
		load_double(&b, d + 1, "%xmm0");
		emit("ucomisd %s, %%xmm0", double_source(&a, d));
		vpush(V_FLAGS, 0, 0, op == OP_FLT ? "a" : "ae");
		return;
	}

	load_double(&a, d, "%xmm0");
	emit("ucomisd %s, %%xmm0", double_source(&b, d + 1));

	if(op == OP_FGT || op == OP_FGE) {
		vpush(V_FLAGS, 0, 0, op == OP_FGT ? "a" : "ae");
		return;
	}

	if(op == OP_FEQ) {
		emit("sete %%al");
		emit("setnp %%cl");
		emit("andb %%cl, %%al");
	} else {
		emit("setne %%al");
		emit("setp %%cl");
		emit("orb %%cl, %%al");
	}
	emit("movzbl %%al, %%eax");
	vpush(V_RAX, 0, 0, NULL);
}

static void unary(opcode_t op) {
	ventry_t a = vpop();
	int32_t  d = vdepth;
	int64_t  folded;

	if(a.kind == V_IMM && fold_unary(op, a.imm, &folded)) {
		vpush(V_IMM, folded, 0, NULL);
		return;
	}

	spill_registers();
	flags_to_rax(&a);

	switch(op) {
		case OP_I2F:
			emit("cvtsi2sdq %s, %%xmm0", place(&a, d, "%rax", "%eax"));
			emit("movq %%xmm0, %%rax");
		break;
		case OP_F2I:
			if(a.kind == V_RAX) {
				emit("movq %%rax, %%xmm0");
				emit("cvttsd2siq %%xmm0, %%rax");
			} else {
				emit("cvttsd2siq %s, %%rax", source(&a, d, "%rcx"));
			}
		break;
		default:
			load(&a, d, "%rax", "%eax");
			switch(op) {
				case OP_NEG:  emit("negq %%rax"); break;
				case OP_NOT:  emit("notq %%rax"); break;
				case OP_FNEG: emit("btcq $63, %%rax"); break;
				case OP_I2C:  emit("movzbl %%al, %%eax"); break;
				default:      break;   /* OP_R2I: the value without its tag */
			}
		break;
	}
	vpush(V_RAX, 0, 0, NULL);
}

/* field offsets beyond the unmapped first page need an explicit null test */
static void null_check_if_far(const char *reg, int64_t offset) {
	if(offset + RT_SLOT_SIZE > 4096) {
		emit("testq %s, %s", reg, reg);
		emit("jz .Lnull%u", current);
		uses_null = true;
	}
}

/*
	The element operand for an array in %rax and the index in %rcx. A
	constant index becomes part of the displacement; otherwise slot arrays
	shift %rcx to a byte offset.
*/
static const char *element(ventry_t *index, int64_t size, int64_t extra) {
	char *buffer = operand_buffer();
	if(index->kind == V_IMM && index->imm >= 0 && index->imm < (1 << 26)) {
		snprintf(buffer, 40, "%" PRId64 "(%%rax)", RT_OBJ_DATA + index->imm * size + extra);
	} else {
		snprintf(buffer, 40, "%" PRId64 "(%%rax,%%rcx)", RT_OBJ_DATA + extra);
	}
	return buffer;
}

static void scale_index(ventry_t *index) {
	if(!(index->kind == V_IMM && index->imm >= 0 && index->imm < (1 << 26))) {
		emit("shlq $4, %%rcx");
	}
}

/* %rax = array, %rcx = index, after the bounds check */
static void array_operands(ventry_t *array, int32_t array_depth, ventry_t *index) {
	if(index->kind == V_RAX || index->kind == V_FLAGS) {
		flags_to_rax(index);
		emit("movq %%rax, %%rcx");
	} else {
		load(index, array_depth + 1, "%rcx", "%ecx");
	}
	load(array, array_depth, "%rax", "%eax");
	emit("cmpq %d(%%rax), %%rcx", RT_OBJ_COUNT);
	emit("jae .Lbounds%u", current);
	uses_bounds = true;
}

static void compile_insn(chip_insn_t *insn) {
	int64_t arg = insn->operand;

	switch(insn->op) {
		case OP_NOP:
		break;

		case OP_PUSH:
		case OP_FPUSH:
			vpush(V_IMM, arg, 0, NULL);
		break;
		case OP_PUSH_0: case OP_PUSH_1: case OP_PUSH_2:
		case OP_PUSH_3: case OP_PUSH_4: case OP_PUSH_5:
			vpush(V_IMM, insn->op - OP_PUSH_0, 0, NULL);
		break;

		case OP_LOAD:
			vpush(V_LOCAL, 0, (uint32_t)arg, NULL);
		break;
		case OP_LOAD_0: case OP_LOAD_1: case OP_LOAD_2:
		case OP_LOAD_3: case OP_LOAD_4: case OP_LOAD_5:
			vpush(V_LOCAL, 0, (uint32_t)(insn->op - OP_LOAD_0), NULL);
		break;

		case OP_STORE:
		case OP_STORE_0: case OP_STORE_1: case OP_STORE_2:
		case OP_STORE_3: case OP_STORE_4: case OP_STORE_5: {
			uint32_t i = insn->op == OP_STORE ? (uint32_t)arg : (uint32_t)(insn->op - OP_STORE_0);
			ventry_t e = vpop();
			if(e.kind == V_LOCAL && e.local == i) {
				break;   /* x = x */
			}
			detach_local(i);
			store_local(&e, vdepth, i);
		}
		break;

		case OP_POP:
			vpop();
		break;
		case OP_DUP: {
			ventry_t *top = &vstack[vdepth - 1];
			if(top->kind == V_IMM || top->kind == V_LOCAL) {
				vpush(top->kind, top->imm, top->local, NULL);
				break;
			}
			if(top->kind == V_FLAGS) {
				flags_to_rax(top);
			}
			if(top->kind == V_RAX) {
				/* the lower copy goes home, the upper one stays in %rax */
				materialize(vdepth - 1);
				vpush(V_RAX, 0, 0, NULL);
				break;
			}
			copy_slot(stack_value(vdepth - 1), stack_value(vdepth));
			vpush(V_MEM, 0, 0, NULL);
		}
		break;
		case OP_DUP_X1:
		case OP_DUP_X2:
		case OP_DUP2: {
			flush();
			int32_t d = vdepth;
			if(insn->op == OP_DUP2) {
				copy_slot(stack_value(d - 2), stack_value(d));
				copy_slot(stack_value(d - 1), stack_value(d + 1));
				vpush(V_MEM, 0, 0, NULL);
			} else {
				/* rotate the top value under the next one or two; copy_slot uses %xmm0 */
				int under = insn->op == OP_DUP_X1 ? 2 : 3;
				emit("movups %s, %%xmm1", stack_value(d - 1));
				for(int i = 1; i < under; i++) {
					copy_slot(stack_value(d - 1 - i), stack_value(d - i));
				}
				emit("movups %%xmm1, %s", stack_value(d - under));
				emit("movups %%xmm1, %s", stack_value(d));
			}
			vpush(V_MEM, 0, 0, NULL);
		}
		break;

		case OP_ADD: case OP_SUB: case OP_MUL:
		case OP_AND: case OP_OR:  case OP_XOR:
			int_binary(insn->op);
		break;
		case OP_SHL: case OP_SHR:
			int_shift(insn->op);
		break;
		case OP_DIV: case OP_MOD:
			int_divide(insn->op);
		break;
		case OP_EQ: case OP_NE: case OP_LT:
		case OP_LE: case OP_GT: case OP_GE:
			int_compare(insn->op);
		break;
		case OP_FADD: case OP_FSUB: case OP_FMUL:
		case OP_FDIV: case OP_FMOD:
			float_binary(insn->op);
		break;
		case OP_FEQ: case OP_FNE: case OP_FLT:
		case OP_FLE: case OP_FGT: case OP_FGE:
			float_compare(insn->op);
		break;
		case OP_NEG: case OP_NOT: case OP_FNEG:
		case OP_I2F: case OP_F2I: case OP_I2C: case OP_R2I:
			unary(insn->op);
		break;

		case OP_JMP:
			flush();
			emit("jmp .L%u_%d", current, insn->target);
		break;
		case OP_JZ:
		case OP_JNZ: {
			ventry_t c      = vpop();
			bool     if_set = insn->op == OP_JNZ;

			if(c.kind == V_IMM) {
				flush();
				if((c.imm != 0) == if_set) {
					emit("jmp .L%u_%d", current, insn->target);
				}
				break;
			}

			/* writing the other entries home only uses moves, the flags survive */
			flush();

			const char *cc;
			if(c.kind == V_FLAGS) {
				cc = if_set ? c.cc : inverse(c.cc);
			} else {
				if(c.kind == V_RAX) {
					emit("testq %%rax, %%rax");
				} else {
					emit("cmpq $0, %s", source(&c, vdepth, "%rcx"));
				}
				cc = if_set ? "ne" : "e";
			}
			emit("j%s .L%u_%d", cc, current, insn->target);
		}
		break;

		case OP_CALL: {
			flush();
			int64_t frame = stack_offset(vdepth - (int32_t)program->methods[arg].nparams) + BIAS;
			emit("pushq %%rbx");
			emit("leaq %" PRId64 "(%%rbx), %%rbx", frame);
			emit("call chip_m%" PRId64, arg);
			emit("popq %%rbx");
			vdepth -= (int32_t)program->methods[arg].nparams;
			vpush(V_MEM, 0, 0, NULL);
		}
		break;
		case OP_CALLVIRT: {
			/* the vtable of the object's class; a null object faults reading its class */
			chip_method_t *named = &program->methods[arg];
			int32_t        first = vdepth - (int32_t)named->nparams;
			flush();
			uses_vtables = true;
			emit("movq %s, %%rax", stack_value(first));
			emit("movl %d(%%rax), %%eax", RT_OBJ_CLASS);
			emit("movq .Lvtables(,%%rax,8), %%rax");
			emit("pushq %%rbx");
			emit("leaq %" PRId64 "(%%rbx), %%rbx", stack_offset(first) + BIAS);
			emit("call *%u(%%rax)", named->vslot * 8);
			emit("popq %%rbx");
			vdepth = first;
			vpush(V_MEM, 0, 0, NULL);
		}
		break;
		case OP_RET: {
			ventry_t e = vpop();
			if(!(e.kind == V_LOCAL && e.local == 0)) {
				store_local(&e, vdepth, 0);
			}
			emit("ret");
		}
		break;
		case OP_SYSCALL: {
			int argc = chip_syscall_argc(arg);
			flush();
			emit("leaq %s, %%rdi", stack_value(vdepth - argc));
			emit("leaq %s, %%rsi", stack_value(vdepth));
			switch(arg) {
#define DEFINE_SYSCALL(number, name, argc, function) case number: emit("call chip_sys_" #function); break;
				CHIP_SYSCALLS
#undef DEFINE_SYSCALL
			}
			vdepth -= argc;
			vpush(V_MEM, 0, 0, NULL);
		}
		break;

		case OP_LDC:
			flush();
			emit("movl $.Lstr%" PRId64 ", %%edi", arg);
			emit("leaq %s, %%rsi", stack_value(vdepth));
			emit("call chip_rt_ldc");
			vpush(V_MEM, 0, 0, NULL);
		break;
		case OP_NEW:
			flush();
			load_imm(program->classes[arg].nfields, "%rdi", "%edi");
			load_imm(arg, "%rsi", "%esi");
			emit("leaq %s, %%rdx", stack_value(vdepth));
			emit("call chip_rt_new");
			vpush(V_MEM, 0, 0, NULL);
		break;
		case OP_NEWARRAY:
			flush();
			emit("leaq %s, %%rdi", stack_value(vdepth - 1));
			load_imm(arg, "%rsi", "%esi");
			emit("call chip_rt_newarray");
		break;


		/*
			Field and array accesses go through the pointer without a null
			test: null faults in the unmapped first page and the fault
			handler reports it. Offsets past that page get an explicit test.
		*/
		case OP_GETFIELD: {
			ventry_t object = vpop();
			int64_t  offset = RT_OBJ_DATA + arg * RT_SLOT_SIZE;
			spill_registers();
			load(&object, vdepth, "%rax", "%eax");
			null_check_if_far("%rax", offset);
			emit("movups %" PRId64 "(%%rax), %%xmm0", offset);
			emit("movups %%xmm0, %s", stack_value(vdepth));
			vpush(V_MEM, 0, 0, NULL);
		}
		break;
		case OP_PUTFIELD: {
			ventry_t value  = vpop();
			ventry_t object = vpop();
			int64_t  offset = RT_OBJ_DATA + arg * RT_SLOT_SIZE;
			char     field[32], tag[32];
			spill_registers();
			flags_to_rax(&value);
			load(&object, vdepth, "%rdx", "%edx");
			null_check_if_far("%rdx", offset);
			snprintf(field, sizeof(field), "%" PRId64 "(%%rdx)", offset);
			snprintf(tag, sizeof(tag), "%" PRId64 "(%%rdx)", offset + RT_SLOT_TAG);
			store_entry(&value, vdepth + 1, field, tag);
		}
		break;

		case OP_GETSTATIC:
			emit("movups .Lstatics+%" PRId64 "(%%rip), %%xmm0", arg * RT_SLOT_SIZE);
			emit("movups %%xmm0, %s", stack_value(vdepth));
			vpush(V_MEM, 0, 0, NULL);
		break;
		case OP_PUTSTATIC: {
			ventry_t value = vpop();
			char     field[48], tag[48];
			snprintf(field, sizeof(field), ".Lstatics+%" PRId64 "(%%rip)", arg * RT_SLOT_SIZE);
			snprintf(tag, sizeof(tag), ".Lstatics+%" PRId64 "(%%rip)", arg * RT_SLOT_SIZE + RT_SLOT_TAG);
			store_entry(&value, vdepth, field, tag);
		}
		break;

		/*
			Classes are numbered depth first, so an object is an instance of
			class C when its class index is in [C, C.last]: one unsigned
			comparison. Arrays have the class index CHIP_NONE.
		*/
		case OP_INSTANCEOF: {
			ventry_t object = vpop();
			uint32_t last   = program->classes[arg].last;
			spill_registers();
			load(&object, vdepth, "%rax", "%eax");
			emit("xorl %%ecx, %%ecx");
			emit("testq %%rax, %%rax");
			emit("je 1f");
			emit("movl %d(%%rax), %%eax", RT_OBJ_CLASS);
			emit("subl $%" PRId64 ", %%eax", arg);
			emit("cmpl $%" PRId64 ", %%eax", (int64_t)last - arg);
			emit("setbe %%cl");
			fprintf(out, "1:\n");
			emit("movl %%ecx, %%eax");
			vpush(V_RAX, 0, 0, NULL);
		}
		break;
		case OP_CHECKCAST: {
			/* the object stays where it is, only its class is tested */
			ventry_t *object = &vstack[vdepth - 1];
			uint32_t  last   = program->classes[arg].last;
			if(object->kind == V_IMM) {
				break;   /* null */
			}
			spill_registers();
			load(object, vdepth - 1, "%rax", "%eax");
			emit("testq %%rax, %%rax");
			emit("je 1f");
			emit("movl %d(%%rax), %%ecx", RT_OBJ_CLASS);
			emit("subl $%" PRId64 ", %%ecx", arg);
			emit("cmpl $%" PRId64 ", %%ecx", (int64_t)last - arg);
			emit("ja .Lcast%u_%u", current, ncast_sites);
			fprintf(out, "1:\n");
			cast_sites = xrealloc(cast_sites, sizeof(uint32_t) * (ncast_sites + 1));
			cast_sites[ncast_sites++] = (uint32_t)arg;
			uses_casts = true;
		}
		break;

		case OP_ALOAD:
		case OP_BALOAD: {
			ventry_t index = vpop();
			ventry_t array = vpop();
			spill_registers();
			array_operands(&array, vdepth, &index);
			if(insn->op == OP_BALOAD) {
				emit("movzbl %s, %%eax", element(&index, 1, 0));
				vpush(V_RAX, 0, 0, NULL);
			} else {
				scale_index(&index);
				emit("movups %s, %%xmm0", element(&index, RT_SLOT_SIZE, 0));
				emit("movups %%xmm0, %s", stack_value(vdepth));
				vpush(V_MEM, 0, 0, NULL);
			}
		}
		break;
		case OP_ASTORE: {
			/* the array goes to %rax, so a value in %rax is written home first */
			if(vstack[vdepth - 1].kind == V_RAX || vstack[vdepth - 1].kind == V_FLAGS) {
				materialize(vdepth - 1);
			}
			ventry_t value = vpop();
			ventry_t index = vpop();
			ventry_t array = vpop();
			spill_registers();
			array_operands(&array, vdepth, &index);
			scale_index(&index);
			if(value.kind == V_IMM) {
				if(fits32(value.imm)) {
					emit("movq $%" PRId64 ", %s", value.imm, element(&index, RT_SLOT_SIZE, 0));
				} else {
					emit("movabsq $%" PRId64 ", %%rdx", value.imm);
					emit("movq %%rdx, %s", element(&index, RT_SLOT_SIZE, 0));
				}
				emit("movb $0, %s", element(&index, RT_SLOT_SIZE, RT_SLOT_TAG));
			} else {
				emit("movups %s, %%xmm0", source(&value, vdepth + 2, "%rdx"));
				emit("movups %%xmm0, %s", element(&index, RT_SLOT_SIZE, 0));
			}
		}
		break;
		case OP_BASTORE: {
			ventry_t value = vpop();
			ventry_t index = vpop();
			ventry_t array = vpop();
			spill_registers();
			if(value.kind != V_IMM) {
				flags_to_rax(&value);
				load(&value, vdepth + 2, "%rdx", "%edx");
			}
			array_operands(&array, vdepth, &index);
			if(value.kind == V_IMM) {
				emit("movb $%d, %s", (int)(int8_t)(value.imm & 0xff), element(&index, 1, 0));
			} else {
				emit("movb %%dl, %s", element(&index, 1, 0));
			}
		}
		break;
		case OP_ALEN: {
			ventry_t array = vpop();
			spill_registers();
			load(&array, vdepth, "%rax", "%eax");
			emit("movq %d(%%rax), %%rax", RT_OBJ_COUNT);
			vpush(V_RAX, 0, 0, NULL);
		}
		break;

		default:
			chip_error(NULL, 0, "internal error: no translation for opcode %d", (int)insn->op);
	}
}

static uint32_t store_target(chip_insn_t *insn) {
	return insn->op == OP_STORE ? (uint32_t)insn->operand : (uint32_t)(insn->op - OP_STORE_0);
}

static bool is_store(opcode_t op) {
	return op == OP_STORE || (op >= OP_STORE_0 && op <= OP_STORE_5);
}

/*
	Finds the locals that only ever receive integers. Each instruction's
	result is "known integer" or unknown (references, fields, array
	elements, call results); at labels nothing is known. Parameters come
	from the caller and are never assumed to be integers.
*/
static void find_int_locals(chip_method_t *method, chip_insn_t *insns, uint32_t count, bool *targeted) {
	bool *known = xmalloc(sizeof(bool) * (method->max_stack + 2));

	int_locals = xrealloc(int_locals, sizeof(bool) * (method->nlocals + 1));
	for(uint32_t l = 0; l < method->nlocals; l++) {
		int_locals[l] = l >= method->nparams;
	}

	for(bool changed = true; changed; ) {
		changed = false;
		int32_t depth = 0;

		for(uint32_t i = 0; i < count; i++) {
			chip_insn_t *insn = &insns[i];
			if(insn->depth < 0) {
				continue;
			}
			if(targeted[i] || depth != insn->depth) {
				depth = insn->depth;
				memset(known, 0, sizeof(bool) * (size_t)depth);
			}

			bool a, b, c;
			switch(insn->op) {
				case OP_PUSH: case OP_FPUSH:
				case OP_PUSH_0: case OP_PUSH_1: case OP_PUSH_2:
				case OP_PUSH_3: case OP_PUSH_4: case OP_PUSH_5:
					known[depth++] = true;
				break;
				case OP_LOAD:
					known[depth++] = int_locals[insn->operand];
				break;
				case OP_LOAD_0: case OP_LOAD_1: case OP_LOAD_2:
				case OP_LOAD_3: case OP_LOAD_4: case OP_LOAD_5:
					known[depth++] = int_locals[insn->op - OP_LOAD_0];
				break;
				case OP_STORE:
				case OP_STORE_0: case OP_STORE_1: case OP_STORE_2:
				case OP_STORE_3: case OP_STORE_4: case OP_STORE_5: {
					uint32_t target = store_target(insn);
					if(!known[--depth] && int_locals[target]) {
						int_locals[target] = false;
						changed = true;
					}
				}
				break;
				case OP_DUP:
					known[depth] = known[depth - 1];
					depth++;
				break;
				case OP_DUP_X1:
					a = known[depth - 2]; b = known[depth - 1];
					known[depth - 2] = b; known[depth - 1] = a; known[depth] = b;
					depth++;
				break;
				case OP_DUP_X2:
					a = known[depth - 3]; b = known[depth - 2]; c = known[depth - 1];
					known[depth - 3] = c; known[depth - 2] = a; known[depth - 1] = b; known[depth] = c;
					depth++;
				break;
				case OP_DUP2:
					known[depth] = known[depth - 2];
					known[depth + 1] = known[depth - 1];
					depth += 2;
				break;
				case OP_GETFIELD:
				case OP_ALOAD:
				case OP_NEWARRAY:
					depth -= chip_opcodes[insn->op].pops;
					known[depth++] = false;
				break;
				case OP_NEW:
				case OP_LDC:
				case OP_GETSTATIC:
					known[depth++] = false;
				break;
				case OP_CHECKCAST:
					known[depth - 1] = false;
				break;
				case OP_CALL:
				case OP_CALLVIRT:
					depth -= (int32_t)program->methods[insn->operand].nparams;
					known[depth++] = false;
				break;
				case OP_SYSCALL:
					/* syscalls return integers or floats */
					depth -= chip_syscall_argc(insn->operand);
					known[depth++] = true;
				break;
				default:
					/* arithmetic, comparisons, conversions, alen, baload: integers; the rest pushes nothing */
					depth -= chip_opcodes[insn->op].pops;
					for(int p = 0; p < chip_opcodes[insn->op].pushes; p++) {
						known[depth++] = true;
					}
				break;
			}
		}
	}

	free(known);
}

static void compile_method(uint32_t m) {
	chip_method_t *method = &program->methods[m];
	chip_insn_t   *insns;
	uint32_t       count;

	if(!chip_method_decode(program, m, &insns, &count)) {
		exit(1);
	}

	current     = m;
	nlocals     = method->nlocals;
	uses_bounds = false;
	uses_null   = false;
	ncast_sites = 0;
	vstack      = xrealloc(vstack, sizeof(ventry_t) * (method->max_stack + 2));
	vdepth      = 0;

	bool *targeted = xcalloc(count + 1, sizeof(bool));
	for(uint32_t i = 0; i < count; i++) {
		if(insns[i].target >= 0) {
			targeted[insns[i].target] = true;
		}
	}

	find_int_locals(method, insns, count, targeted);

	fprintf(out, "\n# %s\n", method->name);
	fprintf(out, "chip_m%u:\n", m);

	/* locals after the parameters start zeroed, so the collector never sees stale references */
	uint32_t zeroed = method->nlocals - method->nparams;
	if(zeroed > 0 && zeroed <= 2) {
		emit("xorps %%xmm0, %%xmm0");
		for(uint32_t l = method->nparams; l < method->nlocals; l++) {
			emit("movups %%xmm0, %s", local_value(l));
		}
	} else if(zeroed > 2) {
		emit("leaq %s, %%rdi", local_value(method->nparams));
		emit("movl $%u, %%ecx", zeroed * 2);
		emit("xorl %%eax, %%eax");
		emit("rep stosq");
	}

	bool reachable_fallthrough = true;

	for(uint32_t i = 0; i < count; i++) {
		chip_insn_t *insn = &insns[i];

		if(insn->depth < 0) {
			reachable_fallthrough = false;
			continue;
		}

		if(targeted[i]) {
			/* every path into a label has the whole stack in memory */
			if(reachable_fallthrough) {
				flush();
			}
			fprintf(out, ".L%u_%u:\n", m, i);
		}

		if(!reachable_fallthrough || targeted[i]) {
			vdepth = insn->depth;
			for(int32_t d = 0; d < vdepth; d++) {
				vstack[d].kind = V_MEM;
			}
		}

		if(vdepth != insn->depth) {
			chip_error(NULL, 0, "internal error: stack depth mismatch in %s", method->name);
		}

		fprintf(out, "\t# %04x %s\n", insn->addr, chip_opcodes[insn->op].mnemonic);

		/* "dup; store x" keeps a computed value: store it once and use x as the copy */
		ventry_t *top = vdepth > 0 ? &vstack[vdepth - 1] : NULL;
		if(insn->op == OP_DUP && i + 1 < count && is_store(insns[i + 1].op) && !targeted[i + 1] &&
		   (top->kind == V_RAX || top->kind == V_FLAGS || top->kind == V_MEM)) {
			uint32_t target = store_target(&insns[i + 1]);
			detach_local(target);
			store_local(top, vdepth - 1, target);
			top->kind  = V_LOCAL;
			top->local = target;
			i++;
			reachable_fallthrough = true;
			continue;
		}

		compile_insn(insn);

		reachable_fallthrough = insn->op != OP_JMP && insn->op != OP_RET;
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

	free(targeted);
	free(insns);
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
	emit("pushq %%rbx");
	emit("call chip_m%u", program->entry);
	emit("popq %%rbx");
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
		"  Compiles a Chip bytecode program (made by 'chip compile') to a\n"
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
		chip_error(NULL, 0, "cannot write %s", asm_path);
	}

	compile_program();

	if(fclose(out) != 0) {
		chip_error(NULL, 0, "cannot write %s", asm_path);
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
