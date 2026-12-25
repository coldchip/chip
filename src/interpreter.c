/*
	The Chip Language Interpreter
	@Copyright Ryan Loh 2023

	Runs verified bytecode. Methods are decoded once up front into a
	compact form: jump targets are instruction indices and register
	operands are byte offsets into the frame, so reading a register is a
	single addressing mode. A frame is a window of registers into the slot
	stack (see runtime.h).

	With GCC and clang, every instruction ends by jumping straight to the
	code of the next one (threaded dispatch, through labels as values),
	which processors predict better than the single jump of a switch.
	Other compilers, and -DCHIP_SWITCH_DISPATCH, get the switch.
*/

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "chip.h"
#include "bytecode.h"
#include "runtime.h"
#include "interpreter.h"

/* -DCHIP_SWITCH_DISPATCH builds the switch with GCC and clang too */
#if defined(__GNUC__) && !defined(CHIP_SWITCH_DISPATCH)
#define THREADED 1
#endif

/*
	A decoded instruction: a, b and c are the operands in the order of the
	instruction's format, with registers as byte offsets into the frame,
	immediates are in imm, and jumps have their target instruction in c.
	A switch has its table in tables[b], b + 1, ... with the default first
	and c entries. Threaded dispatch replaces the opcode with the address
	of the instruction's code.
*/
typedef struct vm_insn_t {
	union {
		uint32_t    op;
		const void *handler;
	};
	uint32_t a, b, c;
	uint32_t addr;
	int64_t  imm;
} vm_insn_t;

/*
	Superinstructions: "li t, n" followed by an instruction that reads t
	runs as one instruction of the interpreter's own that does both and
	skips the second, saving a dispatch. These pairs are a tenth of what
	the games run: loop bounds and other constants that compare-and-branch
	and mul take from a register. A jump to the second instruction still
	finds it on its own. In a superinstruction, a is t, b the other
	register, c the branch target or mul's destination and imm is n.
*/
enum {
	VM_LI_BLT = OP_COUNT,   /* blt x, t: x < n */
	VM_LI_BGE,              /* bge x, t: x >= n */
	VM_LI_BLT_FLIPPED,      /* blt t, x: n < x */
	VM_LI_BGE_FLIPPED,      /* bge t, x: n >= x */
	VM_LI_BEQ,              /* beq x, t or beq t, x */
	VM_LI_BNE,
	VM_LI_MUL,              /* mul d, x, t or mul d, t, x */
	VM_COUNT
};

typedef struct vm_method_t {
	vm_insn_t *code;
	uint32_t   count;
	uint32_t  *tables;
} vm_method_t;

typedef struct frame_t {
	uint32_t  method;
	uint32_t  pc;
	slot_t   *fp;
} frame_t;

static bool is_register(char letter) {
	return letter == 'd' || letter == 'r' || letter == 'b';
}

/* turns "li t, n" and the instruction after it into a superinstruction, if they make one */
static void fuse(vm_insn_t *li, vm_insn_t *next) {
	uint32_t t = li->a;
	uint32_t op, other, target;

	if(li->op != OP_LI) {
		return;
	}
	switch(next->op) {
		case OP_BLT:
		case OP_BGE:
		case OP_BEQ:
		case OP_BNE: {
			bool flipped = next->a == t;
			if(!flipped && next->b != t) {
				return;
			}
			other  = flipped ? next->b : next->a;
			target = next->c;
			op     = next->op == OP_BEQ ? VM_LI_BEQ : next->op == OP_BNE ? VM_LI_BNE :
			         next->op == OP_BLT ? (flipped ? VM_LI_BLT_FLIPPED : VM_LI_BLT) :
			                              (flipped ? VM_LI_BGE_FLIPPED : VM_LI_BGE);
		}
		break;
		case OP_MUL: {
			if(next->b != t && next->c != t) {
				return;
			}
			other  = next->b == t ? next->c : next->b;
			target = next->a;
			op     = VM_LI_MUL;
		}
		break;
		default:
		return;
	}
	li->op = op;
	li->b  = other;
	li->c  = target;
}

static bool translate(chip_program_t *program, uint32_t m, vm_method_t *out) {
	chip_code_t code;
	if(!chip_method_decode(program, m, &code)) {
		return false;
	}

	uint32_t ntables = 0;
	for(uint32_t i = 0; i < code.count; i++) {
		ntables += code.insns[i].ntable;
	}
	out->code   = xcalloc(code.count, sizeof(vm_insn_t));
	out->count  = code.count;
	out->tables = xcalloc(ntables + 1, sizeof(uint32_t));

	uint32_t table = 0;
	for(uint32_t i = 0; i < code.count; i++) {
		chip_insn_t *insn = &code.insns[i];
		vm_insn_t   *vm   = &out->code[i];
		const char  *f    = chip_opcodes[insn->op].format;
		uint32_t    *slot[3] = { &vm->a, &vm->b, &vm->c };
		int          next = 0;

		vm->op   = insn->op;
		vm->addr = insn->addr;
		for(int n = 0; f[n] && f[n] != 't'; n++) {
			if(f[n] == 'i') {
				vm->imm = insn->arg[n];
			} else if(f[n] == 'l') {
				vm->c = (uint32_t)insn->target;
			} else {
				*slot[next++] = (uint32_t)(is_register(f[n]) ? insn->arg[n] * (int64_t)sizeof(slot_t) : insn->arg[n]);
			}
		}
		if(insn->op == OP_SWITCH) {
			vm->b = table;
			vm->c = insn->ntable;
			for(uint32_t t = 0; t < insn->ntable; t++) {
				out->tables[table++] = (uint32_t)insn->table[t];
			}
		}
	}

	chip_code_free(&code);

	for(uint32_t i = 0; i + 1 < out->count; i++) {
		fuse(&out->code[i], &out->code[i + 1]);
	}
	return true;
}

/* the register at byte offset 'offset' of the frame */
#define R(offset)     (*(slot_t *)((char *)fp + (offset)))
#define SET_INT(r, v) (R(r).i = (v), R(r).is_ref = 0)

/* checks that a register holds a non-null object of the expected kind */
#define CHECK_OBJECT(slot, bad_kind) do { \
		if(!(slot).ref) { \
			chip_rt_panic(RT_ERR_NULL, program->methods[method].name, insn->addr, 0, 0); \
		} \
		if(!(slot).is_ref || (bad_kind)) { \
			chip_rt_panic(RT_ERR_ARRAY_KIND, program->methods[method].name, insn->addr, 0, 0); \
		} \
	} while(0)

#define CHECK_INDEX(object, index) do { \
		if((uint64_t)(index) >= (uint64_t)(object)->count) { \
			chip_rt_panic(RT_ERR_BOUNDS, program->methods[method].name, insn->addr, (index), (object)->count); \
		} \
	} while(0)

/* the code of an instruction is CASE(op) ... NEXT */
#ifdef THREADED
#define CASE(op) L_##op:
#define NEXT     do { insn = &code[pc++]; goto *insn->handler; } while(0)
#else
#define CASE(op) case op:
#define NEXT     goto dispatch
#endif

static int run(chip_program_t *program, int argc, char **argv) {
	vm_method_t *methods = xcalloc(program->nmethods, sizeof(vm_method_t));

	for(uint32_t m = 0; m < program->nmethods; m++) {
		if(!translate(program, m, &methods[m])) {
			return 1;
		}
	}

#ifdef THREADED
#define DEFINE_OP(name, mnemonic, format) [name] = &&L_##name,
	static const void *const handlers[VM_COUNT] = {
		CHIP_OPCODES
		[VM_LI_BLT] = &&L_VM_LI_BLT, [VM_LI_BGE] = &&L_VM_LI_BGE,
		[VM_LI_BLT_FLIPPED] = &&L_VM_LI_BLT_FLIPPED, [VM_LI_BGE_FLIPPED] = &&L_VM_LI_BGE_FLIPPED,
		[VM_LI_BEQ] = &&L_VM_LI_BEQ, [VM_LI_BNE] = &&L_VM_LI_BNE, [VM_LI_MUL] = &&L_VM_LI_MUL,
	};
#undef DEFINE_OP
	for(uint32_t m = 0; m < program->nmethods; m++) {
		for(uint32_t i = 0; i < methods[m].count; i++) {
			methods[m].code[i].handler = handlers[methods[m].code[i].op];
		}
	}
#endif

	chip_rt_init();
	chip_rt_set_args(argc, argv);

	slot_t *statics = xcalloc(program->nstatics + 1, sizeof(slot_t));
	chip_rt_set_statics(statics, program->nstatics);

	frame_t   *frames          = NULL;
	uint32_t   depth           = 0;
	uint32_t   frames_capacity = 0;

	uint32_t   callee;
	uint32_t   method = program->entry;
	vm_insn_t *code   = methods[method].code;
	uint32_t   pc     = 0;
	slot_t    *fp     = chip_rt_stack_base;   /* main() gets a null this */

	chip_rt_stack_top = fp + program->methods[method].nregs;

	vm_insn_t *insn;
#ifdef THREADED
	NEXT;
#else
dispatch:
	insn = &code[pc++];
	switch(insn->op) {
#endif
			/* superinstructions: li t, n and the instruction after it, which they skip */
#define LI_BRANCH(condition) \
				SET_INT(insn->a, insn->imm); \
				pc = (condition) ? insn->c : pc + 1; \
				NEXT;
			CASE(VM_LI_BLT)         LI_BRANCH(R(insn->b).i <  insn->imm)
			CASE(VM_LI_BGE)         LI_BRANCH(R(insn->b).i >= insn->imm)
			CASE(VM_LI_BLT_FLIPPED) LI_BRANCH(insn->imm <  R(insn->b).i)
			CASE(VM_LI_BGE_FLIPPED) LI_BRANCH(insn->imm >= R(insn->b).i)
			CASE(VM_LI_BEQ)         LI_BRANCH(R(insn->b).i == insn->imm)
			CASE(VM_LI_BNE)         LI_BRANCH(R(insn->b).i != insn->imm)
#undef LI_BRANCH
			CASE(VM_LI_MUL)
				SET_INT(insn->a, insn->imm);
				SET_INT(insn->c, (int64_t)((uint64_t)R(insn->b).i * (uint64_t)insn->imm));
				pc++;
				NEXT;

			/* constants and moves */
			CASE(OP_LI)
				SET_INT(insn->a, insn->imm);
			NEXT;
			CASE(OP_MV)
				R(insn->a) = R(insn->b);
			NEXT;
			CASE(OP_LDSTR) {
				chip_constant_t *constant = &program->constants[insn->b];
				chip_rt_string(constant->data, constant->length, &R(insn->a));
			}
			NEXT;

			/* integer arithmetic wraps around, computed unsigned to avoid undefined behaviour */
#define INT_BINARY(expression) { \
				uint64_t x = (uint64_t)R(insn->b).i, y = (uint64_t)R(insn->c).i; \
				(void)x; (void)y; \
				SET_INT(insn->a, (int64_t)(expression)); \
			}
#define INT_IMMEDIATE(expression) { \
				uint64_t x = (uint64_t)R(insn->b).i, y = (uint64_t)insn->imm; \
				SET_INT(insn->a, (int64_t)(expression)); \
			}
			CASE(OP_ADD)  INT_BINARY(x + y) NEXT;
			CASE(OP_SUB)  INT_BINARY(x - y) NEXT;
			CASE(OP_MUL)  INT_BINARY(x * y) NEXT;
			CASE(OP_AND)  INT_BINARY(x & y) NEXT;
			CASE(OP_OR)   INT_BINARY(x | y) NEXT;
			CASE(OP_XOR)  INT_BINARY(x ^ y) NEXT;
			CASE(OP_SLL)  INT_BINARY(x << (y & 63)) NEXT;
			CASE(OP_SRA)  INT_BINARY((int64_t)x >> (y & 63)) NEXT;
			CASE(OP_SEQ)  INT_BINARY(x == y) NEXT;
			CASE(OP_SNE)  INT_BINARY(x != y) NEXT;
			CASE(OP_SLT)  INT_BINARY((int64_t)x <  (int64_t)y) NEXT;
			CASE(OP_SLE)  INT_BINARY((int64_t)x <= (int64_t)y) NEXT;
			CASE(OP_ADDI) INT_IMMEDIATE(x + y) NEXT;
			CASE(OP_ANDI) INT_IMMEDIATE(x & y) NEXT;
			CASE(OP_ORI)  INT_IMMEDIATE(x | y) NEXT;
			CASE(OP_XORI) INT_IMMEDIATE(x ^ y) NEXT;
			CASE(OP_SLLI) INT_IMMEDIATE(x << (y & 63)) NEXT;
			CASE(OP_SRAI) INT_IMMEDIATE((int64_t)x >> (y & 63)) NEXT;
#undef INT_BINARY
#undef INT_IMMEDIATE
			/* dividing by 0 stops the program; INT64_MIN / -1 overflows in C, it wraps to INT64_MIN here */
#define INT_DIVIDE(expression, minus_one) { \
				int64_t x = R(insn->b).i, y = R(insn->c).i; \
				if(y == 0) { \
					chip_rt_panic(RT_ERR_DIVIDE_BY_ZERO, program->methods[method].name, insn->addr, 0, 0); \
				} \
				SET_INT(insn->a, y == -1 ? (minus_one) : (expression)); \
			}
			CASE(OP_DIV) INT_DIVIDE(x / y, (int64_t)(0 - (uint64_t)x)) NEXT;
			CASE(OP_REM) INT_DIVIDE(x % y, 0) NEXT;
#undef INT_DIVIDE
			CASE(OP_NEG)
				SET_INT(insn->a, (int64_t)(0 - (uint64_t)R(insn->b).i));
			NEXT;

			/* floats */
#define FLOAT_BINARY(expression) { \
				double x = R(insn->b).f, y = R(insn->c).f; \
				R(insn->a).f      = (expression); \
				R(insn->a).is_ref = 0; \
			}
#define FLOAT_COMPARE(expression) { \
				double x = R(insn->b).f, y = R(insn->c).f; \
				SET_INT(insn->a, (expression)); \
			}
			CASE(OP_FADD) FLOAT_BINARY(x + y) NEXT;
			CASE(OP_FSUB) FLOAT_BINARY(x - y) NEXT;
			CASE(OP_FMUL) FLOAT_BINARY(x * y) NEXT;
			CASE(OP_FDIV) FLOAT_BINARY(x / y) NEXT;
			CASE(OP_FREM) FLOAT_BINARY(chip_rt_fmod(x, y)) NEXT;
			CASE(OP_FEQ)  FLOAT_COMPARE(x == y) NEXT;
			CASE(OP_FLT)  FLOAT_COMPARE(x <  y) NEXT;
			CASE(OP_FLE)  FLOAT_COMPARE(x <= y) NEXT;
#undef FLOAT_BINARY
#undef FLOAT_COMPARE
			CASE(OP_FNEG)
				R(insn->a).f      = -R(insn->b).f;
				R(insn->a).is_ref = 0;
			NEXT;
			CASE(OP_I2F)
				R(insn->a).f      = (double)R(insn->b).i;
				R(insn->a).is_ref = 0;
			NEXT;
			CASE(OP_F2I)
				SET_INT(insn->a, chip_rt_f2i(R(insn->b).f));
			NEXT;

			/* control */
			CASE(OP_J)
				pc = insn->c;
			NEXT;
			CASE(OP_BEQ)
				if(R(insn->a).i == R(insn->b).i) {
					pc = insn->c;
				}
			NEXT;
			CASE(OP_BNE)
				if(R(insn->a).i != R(insn->b).i) {
					pc = insn->c;
				}
			NEXT;
			CASE(OP_BLT)
				if(R(insn->a).i < R(insn->b).i) {
					pc = insn->c;
				}
			NEXT;
			CASE(OP_BGE)
				if(R(insn->a).i >= R(insn->b).i) {
					pc = insn->c;
				}
			NEXT;
			CASE(OP_BEQZ)
				if(R(insn->a).i == 0) {
					pc = insn->c;
				}
			NEXT;
			CASE(OP_BNEZ)
				if(R(insn->a).i != 0) {
					pc = insn->c;
				}
			NEXT;
			CASE(OP_SWITCH) {
				uint64_t  index = (uint64_t)R(insn->a).i;
				uint32_t *table = methods[method].tables + insn->b;
				pc = index < insn->c - 1 ? table[index + 1] : table[0];
			}
			NEXT;
			CASE(OP_CALLVIRT) {
				/* 'this' is the first argument, its class's vtable has the method at the named method's slot */
				chip_method_t *named  = &program->methods[insn->b];
				slot_t        *object = &R(insn->a);
				CHECK_OBJECT(*object, object->ref->kind != RT_KIND_OBJECT);
				chip_class_t  *class  = &program->classes[object->ref->class];
				callee = named->vslot < class->nvtable ? class->vtable[named->vslot] : CHIP_NONE;
				if(callee == CHIP_NONE || program->methods[callee].nparams != named->nparams) {
					chip_rt_panic(RT_ERR_ARRAY_KIND, program->methods[method].name, insn->addr, 0, 0);
				}
			}
			goto call;
			CASE(OP_CALL)
				callee = insn->b;
			call: {
				chip_method_t *target = &program->methods[callee];

				if(depth == frames_capacity) {
					frames_capacity = frames_capacity ? frames_capacity * 2 : 256;
					frames = xrealloc(frames, sizeof(frame_t) * frames_capacity);
				}
				frames[depth].method = method;
				frames[depth].pc     = pc;
				frames[depth].fp     = fp;
				depth++;

				/* the arguments become the callee's first registers */
				fp = &R(insn->a);
				if(fp + target->nregs > chip_rt_stack_top) {
					if(fp + target->nregs > chip_rt_stack_limit) {
						chip_rt_panic(RT_ERR_STACK_OVERFLOW, target->name, -1, 0, 0);
					}
					chip_rt_stack_top = fp + target->nregs;
				}

				method = callee;
				code   = methods[callee].code;
				pc     = 0;
			}
			NEXT;
			CASE(OP_RET) {
				/* the result goes to register 0, which is the caller's register of the first argument */
				fp[0] = R(insn->a);

				if(depth == 0) {
					fflush(stdout);
					for(uint32_t m = 0; m < program->nmethods; m++) {
						free(methods[m].code);
						free(methods[m].tables);
					}
					free(methods);
					free(frames);
					free(statics);
					return 0;
				}

				depth--;
				method = frames[depth].method;
				pc     = frames[depth].pc;
				fp     = frames[depth].fp;
				code   = methods[method].code;
			}
			NEXT;
			CASE(OP_SYSCALL) {
				slot_t *args = &R(insn->a);
				switch(insn->b) {
#define DEFINE_SYSCALL(number, name, argc, function) case number: chip_sys_##function(args); break;
					CHIP_SYSCALLS
#undef DEFINE_SYSCALL
				}
			}
			NEXT;

			/* objects and arrays */
			CASE(OP_NEW)
				chip_rt_new(program->classes[insn->b].nfields, insn->b, &R(insn->a));
			NEXT;
			CASE(OP_GETFIELD) {
				slot_t *object = &R(insn->b);
				CHECK_OBJECT(*object, object->ref->kind != RT_KIND_OBJECT || insn->c >= object->ref->count);
				R(insn->a) = object->ref->slots[insn->c];
			}
			NEXT;
			CASE(OP_PUTFIELD) {
				slot_t *object = &R(insn->b);
				CHECK_OBJECT(*object, object->ref->kind != RT_KIND_OBJECT || insn->c >= object->ref->count);
				object->ref->slots[insn->c] = R(insn->a);
			}
			NEXT;
			CASE(OP_GETSTATIC)
				R(insn->a) = statics[insn->b];
			NEXT;
			CASE(OP_PUTSTATIC)
				statics[insn->b] = R(insn->a);
			NEXT;
			CASE(OP_NEWARRAY)
				if(R(insn->b).i < 0) {
					chip_rt_panic(RT_ERR_NEGATIVE_SIZE, program->methods[method].name, insn->addr, R(insn->b).i, 0);
				}
				chip_rt_newarray(R(insn->b).i, insn->c, &R(insn->a));
			NEXT;
			CASE(OP_ALOAD) {
				slot_t  array = R(insn->b);
				int64_t index = R(insn->c).i;
				CHECK_OBJECT(array, array.ref->kind != RT_KIND_SLOTS);
				CHECK_INDEX(array.ref, index);
				R(insn->a) = array.ref->slots[index];
			}
			NEXT;
			CASE(OP_ASTORE) {
				slot_t  array = R(insn->b);
				int64_t index = R(insn->c).i;
				CHECK_OBJECT(array, array.ref->kind != RT_KIND_SLOTS);
				CHECK_INDEX(array.ref, index);
				array.ref->slots[index] = R(insn->a);
			}
			NEXT;
			CASE(OP_BALOAD) {
				slot_t  array = R(insn->b);
				int64_t index = R(insn->c).i;
				CHECK_OBJECT(array, array.ref->kind != RT_KIND_BYTES);
				CHECK_INDEX(array.ref, index);
				SET_INT(insn->a, ((uint8_t *)array.ref->slots)[index]);
			}
			NEXT;
			CASE(OP_BASTORE) {
				slot_t  array = R(insn->b);
				int64_t index = R(insn->c).i;
				CHECK_OBJECT(array, array.ref->kind != RT_KIND_BYTES);
				CHECK_INDEX(array.ref, index);
				((uint8_t *)array.ref->slots)[index] = (uint8_t)R(insn->a).i;
			}
			NEXT;
			CASE(OP_ALEN) {
				slot_t array = R(insn->b);
				CHECK_OBJECT(array, array.ref->kind == RT_KIND_OBJECT);
				SET_INT(insn->a, array.ref->count);
			}
			NEXT;
			CASE(OP_INSTANCEOF) {
				object_t *object = R(insn->b).is_ref ? R(insn->b).ref : NULL;
				SET_INT(insn->a, object && object->kind == RT_KIND_OBJECT && chip_is_instance(program, object->class, insn->c));
			}
			NEXT;
			CASE(OP_CHECKCAST) {
				object_t *object = R(insn->a).is_ref ? R(insn->a).ref : NULL;
				if(R(insn->a).i != 0 && !(object && object->kind == RT_KIND_OBJECT && chip_is_instance(program, object->class, insn->b))) {
					const char *from = !object ? "an int" : object->kind == RT_KIND_OBJECT ? program->classes[object->class].name : "an array";
					chip_rt_fail(program->methods[method].name, insn->addr, "cannot cast %s to %s", from, program->classes[insn->b].name);
				}
			}
			NEXT;

#ifndef THREADED
			default:
				fprintf(stderr, "runtime error: illegal instruction %u\n", insn->op);
				return 1;
	}
#endif
}

int interpreter(const char *path, int argc, char **argv) {
	chip_program_t program;

	if(!chip_program_read(&program, path)) {
		return 1;
	}

	int status = run(&program, argc, argv);
	chip_program_free(&program);
	return status;
}
