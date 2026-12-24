/*
	The Chip Language Interpreter
	@Copyright Ryan Loh 2023

	Runs verified bytecode. Methods are decoded once up front, so the loop
	works on instructions whose jump targets are already instruction
	indices. The slot stack layout is described in runtime.h.
*/

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "chip.h"
#include "bytecode.h"
#include "runtime.h"
#include "interpreter.h"

typedef struct frame_t {
	uint32_t  method;
	uint32_t  pc;
	slot_t   *fp;
} frame_t;

typedef struct decoded_t {
	chip_insn_t *insns;
	uint32_t     count;
} decoded_t;

#define PUSH_INT(value)  (sp->i = (value), sp->is_ref = 0, sp++)

/* checks that a slot holds a non-null object of the given kind */
#define CHECK_OBJECT(slot, expected) do { \
		if(!(slot).ref) { \
			chip_rt_panic(RT_ERR_NULL, program->methods[method].name, insn->addr, 0, 0); \
		} \
		if(!(slot).is_ref || (expected)) { \
			chip_rt_panic(RT_ERR_ARRAY_KIND, program->methods[method].name, insn->addr, 0, 0); \
		} \
	} while(0)

#define CHECK_INDEX(object, index) do { \
		if((uint64_t)(index) >= (uint64_t)(object)->count) { \
			chip_rt_panic(RT_ERR_BOUNDS, program->methods[method].name, insn->addr, (index), (object)->count); \
		} \
	} while(0)

int interpreter_run(chip_program_t *program, int argc, char **argv) {
	decoded_t *decoded = xcalloc(program->nmethods, sizeof(decoded_t));

	for(uint32_t m = 0; m < program->nmethods; m++) {
		if(!chip_method_decode(program, m, &decoded[m].insns, &decoded[m].count)) {
			return 1;
		}
	}

	chip_rt_init();
	chip_rt_set_args(argc, argv);

	slot_t *statics = xcalloc(program->nstatics + 1, sizeof(slot_t));
	chip_rt_set_statics(statics, program->nstatics);

	frame_t  *frames          = NULL;
	uint32_t  depth           = 0;
	uint32_t  frames_capacity = 0;

	uint32_t     callee;
	uint32_t     method = program->entry;
	chip_insn_t *code   = decoded[method].insns;
	uint32_t     pc     = 0;
	slot_t      *fp     = chip_rt_stack_base;
	slot_t      *sp;

	/* main() gets a null this, its other locals start zeroed (calloc) */
	sp = fp + program->methods[method].nlocals;

	for(;;) {
		chip_insn_t *insn = &code[pc++];

		switch(insn->op) {
			case OP_NOP:
			break;

			/* constants */
			case OP_PUSH: {
				PUSH_INT(insn->operand);
			}
			break;
			case OP_PUSH_0: case OP_PUSH_1: case OP_PUSH_2:
			case OP_PUSH_3: case OP_PUSH_4: case OP_PUSH_5: {
				PUSH_INT(insn->op - OP_PUSH_0);
			}
			break;
			case OP_FPUSH: {
				PUSH_INT(insn->operand);
			}
			break;
			case OP_LDC: {
				chip_constant_t *constant = &program->constants[insn->operand];
				chip_rt_string(constant->data, constant->length, sp);
				sp++;
			}
			break;

			/* stack */
			case OP_POP: {
				sp--;
			}
			break;
			case OP_DUP: {
				sp[0] = sp[-1];
				sp++;
			}
			break;
			case OP_DUP_X1: {
				slot_t a = sp[-2], b = sp[-1];
				sp[-2] = b;
				sp[-1] = a;
				sp[0]  = b;
				sp++;
			}
			break;
			case OP_DUP_X2: {
				slot_t a = sp[-3], b = sp[-2], c = sp[-1];
				sp[-3] = c;
				sp[-2] = a;
				sp[-1] = b;
				sp[0]  = c;
				sp++;
			}
			break;
			case OP_DUP2: {
				sp[0] = sp[-2];
				sp[1] = sp[-1];
				sp += 2;
			}
			break;

			/* locals */
			case OP_LOAD: {
				*sp++ = fp[insn->operand];
			}
			break;
			case OP_LOAD_0: case OP_LOAD_1: case OP_LOAD_2:
			case OP_LOAD_3: case OP_LOAD_4: case OP_LOAD_5: {
				*sp++ = fp[insn->op - OP_LOAD_0];
			}
			break;
			case OP_STORE: {
				fp[insn->operand] = *--sp;
			}
			break;
			case OP_STORE_0: case OP_STORE_1: case OP_STORE_2:
			case OP_STORE_3: case OP_STORE_4: case OP_STORE_5: {
				fp[insn->op - OP_STORE_0] = *--sp;
			}
			break;

			/* integer arithmetic wraps around, computed unsigned to avoid undefined behaviour */
#define INT_BINARY(expression) { \
				uint64_t a = (uint64_t)sp[-2].i, b = (uint64_t)sp[-1].i; \
				(void)a; (void)b; \
				sp--; \
				sp[-1].i      = (int64_t)(expression); \
				sp[-1].is_ref = 0; \
			}
			case OP_ADD: INT_BINARY(a + b) break;
			case OP_SUB: INT_BINARY(a - b) break;
			case OP_MUL: INT_BINARY(a * b) break;
			case OP_AND: INT_BINARY(a & b) break;
			case OP_OR:  INT_BINARY(a | b) break;
			case OP_XOR: INT_BINARY(a ^ b) break;
			case OP_SHL: INT_BINARY(a << (b & 63)) break;
			case OP_SHR: INT_BINARY((int64_t)a >> (b & 63)) break;
			case OP_EQ:  INT_BINARY(a == b) break;
			case OP_NE:  INT_BINARY(a != b) break;
			case OP_LT:  INT_BINARY((int64_t)a <  (int64_t)b) break;
			case OP_LE:  INT_BINARY((int64_t)a <= (int64_t)b) break;
			case OP_GT:  INT_BINARY((int64_t)a >  (int64_t)b) break;
			case OP_GE:  INT_BINARY((int64_t)a >= (int64_t)b) break;
#undef INT_BINARY
			case OP_DIV:
			case OP_MOD: {
				int64_t a = sp[-2].i, b = sp[-1].i;
				if(b == 0) {
					chip_rt_panic(RT_ERR_DIVIDE_BY_ZERO, program->methods[method].name, insn->addr, 0, 0);
				}
				int64_t result;
				if(b == -1) {
					/* INT64_MIN / -1 overflows in C, it wraps to INT64_MIN here */
					result = insn->op == OP_DIV ? (int64_t)(0 - (uint64_t)a) : 0;
				} else {
					result = insn->op == OP_DIV ? a / b : a % b;
				}
				sp--;
				sp[-1].i      = result;
				sp[-1].is_ref = 0;
			}
			break;
			case OP_NEG: {
				sp[-1].i      = (int64_t)(0 - (uint64_t)sp[-1].i);
				sp[-1].is_ref = 0;
			}
			break;
			case OP_NOT: {
				sp[-1].i      = ~sp[-1].i;
				sp[-1].is_ref = 0;
			}
			break;

			/* float arithmetic */
#define FLOAT_BINARY(expression) { \
				double a = sp[-2].f, b = sp[-1].f; \
				sp--; \
				sp[-1].f      = (expression); \
				sp[-1].is_ref = 0; \
			}
#define FLOAT_COMPARE(expression) { \
				double a = sp[-2].f, b = sp[-1].f; \
				sp--; \
				sp[-1].i      = (expression); \
				sp[-1].is_ref = 0; \
			}
			case OP_FADD: FLOAT_BINARY(a + b) break;
			case OP_FSUB: FLOAT_BINARY(a - b) break;
			case OP_FMUL: FLOAT_BINARY(a * b) break;
			case OP_FDIV: FLOAT_BINARY(a / b) break;
			case OP_FMOD: FLOAT_BINARY(chip_rt_fmod(a, b)) break;
			case OP_FEQ:  FLOAT_COMPARE(a == b) break;
			case OP_FNE:  FLOAT_COMPARE(a != b) break;
			case OP_FLT:  FLOAT_COMPARE(a <  b) break;
			case OP_FLE:  FLOAT_COMPARE(a <= b) break;
			case OP_FGT:  FLOAT_COMPARE(a >  b) break;
			case OP_FGE:  FLOAT_COMPARE(a >= b) break;
#undef FLOAT_BINARY
#undef FLOAT_COMPARE
			case OP_FNEG: {
				sp[-1].f      = -sp[-1].f;
				sp[-1].is_ref = 0;
			}
			break;

			/* conversions */
			case OP_I2F: {
				sp[-1].f      = (double)sp[-1].i;
				sp[-1].is_ref = 0;
			}
			break;
			case OP_F2I: {
				sp[-1].i      = chip_rt_f2i(sp[-1].f);
				sp[-1].is_ref = 0;
			}
			break;
			case OP_I2C: {
				sp[-1].i      = sp[-1].i & 0xff;
				sp[-1].is_ref = 0;
			}
			break;
			case OP_R2I: {
				sp[-1].is_ref = 0;
			}
			break;

			/* control flow */
			case OP_JMP: {
				pc = (uint32_t)insn->target;
			}
			break;
			case OP_JZ: {
				if((--sp)->i == 0) {
					pc = (uint32_t)insn->target;
				}
			}
			break;
			case OP_JNZ: {
				if((--sp)->i != 0) {
					pc = (uint32_t)insn->target;
				}
			}
			break;
			case OP_CALLVIRT: {
				/* the object is the first argument, its class's vtable has the method at the named method's slot */
				chip_method_t *named  = &program->methods[insn->operand];
				slot_t        *object = sp - named->nparams;
				CHECK_OBJECT(*object, object->ref->kind != RT_KIND_OBJECT);
				chip_class_t  *class  = &program->classes[object->ref->class];
				callee = named->vslot < class->nvtable ? class->vtable[named->vslot] : CHIP_NONE;
				if(callee == CHIP_NONE || program->methods[callee].nparams != named->nparams) {
					chip_rt_panic(RT_ERR_ARRAY_KIND, program->methods[method].name, insn->addr, 0, 0);
				}
			}
			goto call;
			case OP_CALL: {
				callee = (uint32_t)insn->operand;
			}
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

				/* the arguments on our stack become the callee's first locals */
				fp = sp - target->nparams;
				if(fp + target->nlocals + target->max_stack > chip_rt_stack_limit) {
					chip_rt_panic(RT_ERR_STACK_OVERFLOW, target->name, -1, 0, 0);
				}
				memset(fp + target->nparams, 0, sizeof(slot_t) * (target->nlocals - target->nparams));
				sp = fp + target->nlocals;

				method = callee;
				code   = decoded[callee].insns;
				pc     = 0;
			}
			break;
			case OP_RET: {
				/* the result replaces the callee's frame */
				*fp = sp[-1];
				sp  = fp + 1;

				if(depth == 0) {
					fflush(stdout);
					for(uint32_t m = 0; m < program->nmethods; m++) {
						free(decoded[m].insns);
					}
					free(decoded);
					free(frames);
					free(statics);
					return 0;
				}

				depth--;
				method = frames[depth].method;
				pc     = frames[depth].pc;
				fp     = frames[depth].fp;
				code   = decoded[method].insns;
			}
			break;
			case OP_SYSCALL: {
				int     argc = chip_syscall_argc(insn->operand);
				slot_t *args = sp - argc;
				switch(insn->operand) {
#define DEFINE_SYSCALL(number, name, argc, function) case number: chip_sys_##function(args, sp); break;
					CHIP_SYSCALLS
#undef DEFINE_SYSCALL
				}
				sp = args + 1;
			}
			break;

			/* objects and arrays */
			case OP_NEW: {
				chip_rt_new(program->classes[insn->operand].nfields, insn->operand, sp);
				sp++;
			}
			break;
			case OP_GETFIELD: {
				CHECK_OBJECT(sp[-1], sp[-1].ref->kind != RT_KIND_OBJECT || insn->operand >= sp[-1].ref->count);
				sp[-1] = sp[-1].ref->slots[insn->operand];
			}
			break;
			case OP_PUTFIELD: {
				CHECK_OBJECT(sp[-2], sp[-2].ref->kind != RT_KIND_OBJECT || insn->operand >= sp[-2].ref->count);
				sp[-2].ref->slots[insn->operand] = sp[-1];
				sp -= 2;
			}
			break;
			case OP_GETSTATIC: {
				*sp++ = statics[insn->operand];
			}
			break;
			case OP_PUTSTATIC: {
				statics[insn->operand] = *--sp;
			}
			break;
			case OP_NEWARRAY: {
				if(sp[-1].i < 0) {
					chip_rt_panic(RT_ERR_NEGATIVE_SIZE, program->methods[method].name, insn->addr, sp[-1].i, 0);
				}
				chip_rt_newarray(&sp[-1], insn->operand);
			}
			break;
			case OP_ALOAD: {
				CHECK_OBJECT(sp[-2], sp[-2].ref->kind != RT_KIND_SLOTS);
				CHECK_INDEX(sp[-2].ref, sp[-1].i);
				sp[-2] = sp[-2].ref->slots[sp[-1].i];
				sp--;
			}
			break;
			case OP_ASTORE: {
				CHECK_OBJECT(sp[-3], sp[-3].ref->kind != RT_KIND_SLOTS);
				CHECK_INDEX(sp[-3].ref, sp[-2].i);
				sp[-3].ref->slots[sp[-2].i] = sp[-1];
				sp -= 3;
			}
			break;
			case OP_BALOAD: {
				CHECK_OBJECT(sp[-2], sp[-2].ref->kind != RT_KIND_BYTES);
				CHECK_INDEX(sp[-2].ref, sp[-1].i);
				int64_t value = ((uint8_t *)sp[-2].ref->slots)[sp[-1].i];
				sp--;
				sp[-1].i      = value;
				sp[-1].is_ref = 0;
			}
			break;
			case OP_BASTORE: {
				CHECK_OBJECT(sp[-3], sp[-3].ref->kind != RT_KIND_BYTES);
				CHECK_INDEX(sp[-3].ref, sp[-2].i);
				((uint8_t *)sp[-3].ref->slots)[sp[-2].i] = (uint8_t)sp[-1].i;
				sp -= 3;
			}
			break;
			case OP_ALEN: {
				CHECK_OBJECT(sp[-1], sp[-1].ref->kind == RT_KIND_OBJECT);
				sp[-1].i      = sp[-1].ref->count;
				sp[-1].is_ref = 0;
			}
			break;
			case OP_INSTANCEOF: {
				object_t *object = sp[-1].is_ref ? sp[-1].ref : NULL;
				sp[-1].i      = object && object->kind == RT_KIND_OBJECT && chip_is_instance(program, object->class, (uint32_t)insn->operand);
				sp[-1].is_ref = 0;
			}
			break;
			case OP_CHECKCAST: {
				object_t *object = sp[-1].is_ref ? sp[-1].ref : NULL;
				if(sp[-1].i != 0 && !(object && object->kind == RT_KIND_OBJECT && chip_is_instance(program, object->class, (uint32_t)insn->operand))) {
					const char *from = !object ? "an int" : object->kind == RT_KIND_OBJECT ? program->classes[object->class].name : "an array";
					chip_rt_fail(program->methods[method].name, insn->addr, "cannot cast %s to %s", from, program->classes[insn->operand].name);
				}
			}
			break;

			default: {
				fprintf(stderr, "runtime error: illegal instruction %d\n", insn->op);
				return 1;
			}
		}
	}
}

int interpreter(const char *path, int argc, char **argv) {
	chip_program_t program;

	if(!chip_program_read(&program, path)) {
		return 1;
	}

	int status = interpreter_run(&program, argc, argv);
	chip_program_free(&program);
	return status;
}
