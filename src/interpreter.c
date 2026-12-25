/*
	The Chip Language Interpreter
	@Copyright Ryan Loh 2023

	Runs verified bytecode. Methods are decoded once up front into a
	compact form whose jump targets are instruction indices. A frame is a
	window of registers into the slot stack (see runtime.h); fp[n] is
	register n of the running method.
*/

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "chip.h"
#include "bytecode.h"
#include "runtime.h"
#include "interpreter.h"

/*
	A decoded instruction: a, b and c are the operands in the order of the
	instruction's format, immediates are in imm, and jumps have their target
	instruction in c. A switch has its table in tables[b], b + 1, ... with
	the default first and c entries.
*/
typedef struct vm_insn_t {
	uint32_t op;
	uint32_t a, b, c;
	int64_t  imm;
	uint32_t addr;
} vm_insn_t;

typedef struct vm_method_t {
	vm_insn_t *code;
	uint32_t  *tables;
} vm_method_t;

typedef struct frame_t {
	uint32_t  method;
	uint32_t  pc;
	slot_t   *fp;
} frame_t;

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
				*slot[next++] = (uint32_t)insn->arg[n];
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
	return true;
}

#define R(n)          fp[(n)]
#define SET_INT(n, v) (fp[(n)].i = (v), fp[(n)].is_ref = 0)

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

static int run(chip_program_t *program, int argc, char **argv) {
	vm_method_t *methods = xcalloc(program->nmethods, sizeof(vm_method_t));

	for(uint32_t m = 0; m < program->nmethods; m++) {
		if(!translate(program, m, &methods[m])) {
			return 1;
		}
	}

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

	for(;;) {
		vm_insn_t *insn = &code[pc++];

		switch(insn->op) {
			/* constants and moves */
			case OP_LI:
				SET_INT(insn->a, insn->imm);
			break;
			case OP_MV:
				R(insn->a) = R(insn->b);
			break;
			case OP_LDSTR: {
				chip_constant_t *constant = &program->constants[insn->b];
				chip_rt_string(constant->data, constant->length, &R(insn->a));
			}
			break;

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
			case OP_ADD:  INT_BINARY(x + y) break;
			case OP_SUB:  INT_BINARY(x - y) break;
			case OP_MUL:  INT_BINARY(x * y) break;
			case OP_AND:  INT_BINARY(x & y) break;
			case OP_OR:   INT_BINARY(x | y) break;
			case OP_XOR:  INT_BINARY(x ^ y) break;
			case OP_SLL:  INT_BINARY(x << (y & 63)) break;
			case OP_SRA:  INT_BINARY((int64_t)x >> (y & 63)) break;
			case OP_SEQ:  INT_BINARY(x == y) break;
			case OP_SNE:  INT_BINARY(x != y) break;
			case OP_SLT:  INT_BINARY((int64_t)x <  (int64_t)y) break;
			case OP_SLE:  INT_BINARY((int64_t)x <= (int64_t)y) break;
			case OP_ADDI: INT_IMMEDIATE(x + y) break;
			case OP_ANDI: INT_IMMEDIATE(x & y) break;
			case OP_ORI:  INT_IMMEDIATE(x | y) break;
			case OP_XORI: INT_IMMEDIATE(x ^ y) break;
			case OP_SLLI: INT_IMMEDIATE(x << (y & 63)) break;
			case OP_SRAI: INT_IMMEDIATE((int64_t)x >> (y & 63)) break;
#undef INT_BINARY
#undef INT_IMMEDIATE
			case OP_DIV:
			case OP_REM: {
				int64_t x = R(insn->b).i, y = R(insn->c).i;
				if(y == 0) {
					chip_rt_panic(RT_ERR_DIVIDE_BY_ZERO, program->methods[method].name, insn->addr, 0, 0);
				}
				int64_t result;
				if(y == -1) {
					/* INT64_MIN / -1 overflows in C, it wraps to INT64_MIN here */
					result = insn->op == OP_DIV ? (int64_t)(0 - (uint64_t)x) : 0;
				} else {
					result = insn->op == OP_DIV ? x / y : x % y;
				}
				SET_INT(insn->a, result);
			}
			break;
			case OP_NEG:
				SET_INT(insn->a, (int64_t)(0 - (uint64_t)R(insn->b).i));
			break;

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
			case OP_FADD: FLOAT_BINARY(x + y) break;
			case OP_FSUB: FLOAT_BINARY(x - y) break;
			case OP_FMUL: FLOAT_BINARY(x * y) break;
			case OP_FDIV: FLOAT_BINARY(x / y) break;
			case OP_FREM: FLOAT_BINARY(chip_rt_fmod(x, y)) break;
			case OP_FEQ:  FLOAT_COMPARE(x == y) break;
			case OP_FLT:  FLOAT_COMPARE(x <  y) break;
			case OP_FLE:  FLOAT_COMPARE(x <= y) break;
#undef FLOAT_BINARY
#undef FLOAT_COMPARE
			case OP_FNEG:
				R(insn->a).f      = -R(insn->b).f;
				R(insn->a).is_ref = 0;
			break;
			case OP_I2F:
				R(insn->a).f      = (double)R(insn->b).i;
				R(insn->a).is_ref = 0;
			break;
			case OP_F2I:
				SET_INT(insn->a, chip_rt_f2i(R(insn->b).f));
			break;

			/* control */
			case OP_J:
				pc = insn->c;
			break;
			case OP_BEQ:
				if(R(insn->a).i == R(insn->b).i) {
					pc = insn->c;
				}
			break;
			case OP_BNE:
				if(R(insn->a).i != R(insn->b).i) {
					pc = insn->c;
				}
			break;
			case OP_BLT:
				if(R(insn->a).i < R(insn->b).i) {
					pc = insn->c;
				}
			break;
			case OP_BGE:
				if(R(insn->a).i >= R(insn->b).i) {
					pc = insn->c;
				}
			break;
			case OP_BEQZ:
				if(R(insn->a).i == 0) {
					pc = insn->c;
				}
			break;
			case OP_BNEZ:
				if(R(insn->a).i != 0) {
					pc = insn->c;
				}
			break;
			case OP_SWITCH: {
				uint64_t  index = (uint64_t)R(insn->a).i;
				uint32_t *table = methods[method].tables + insn->b;
				pc = index < insn->c - 1 ? table[index + 1] : table[0];
			}
			break;
			case OP_CALLVIRT: {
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
			case OP_CALL:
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
			break;
			case OP_RET: {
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
			break;
			case OP_SYSCALL: {
				slot_t *args = &R(insn->a);
				switch(insn->b) {
#define DEFINE_SYSCALL(number, name, argc, function) case number: chip_sys_##function(args); break;
					CHIP_SYSCALLS
#undef DEFINE_SYSCALL
				}
			}
			break;

			/* objects and arrays */
			case OP_NEW:
				chip_rt_new(program->classes[insn->b].nfields, insn->b, &R(insn->a));
			break;
			case OP_NEWLOCAL: {
				/* the header takes the last 8 bytes of register c and register c + 1, the fields follow */
				uint32_t  nfields = program->classes[insn->b].nfields;
				object_t *object  = (object_t *)((char *)&R(insn->c) + 8);
				R(insn->c).i  = 0;
				object->next  = NULL;
				object->count = nfields;
				object->kind  = RT_KIND_OBJECT;
				object->marked = 0;
				object->class = insn->b;
				memset(object->slots, 0, sizeof(slot_t) * nfields);
				R(insn->a).ref    = object;
				R(insn->a).is_ref = 1;
			}
			break;
			case OP_GETFIELD: {
				slot_t *object = &R(insn->b);
				CHECK_OBJECT(*object, object->ref->kind != RT_KIND_OBJECT || insn->c >= object->ref->count);
				R(insn->a) = object->ref->slots[insn->c];
			}
			break;
			case OP_PUTFIELD: {
				slot_t *object = &R(insn->b);
				CHECK_OBJECT(*object, object->ref->kind != RT_KIND_OBJECT || insn->c >= object->ref->count);
				object->ref->slots[insn->c] = R(insn->a);
			}
			break;
			case OP_GETSTATIC:
				R(insn->a) = statics[insn->b];
			break;
			case OP_PUTSTATIC:
				statics[insn->b] = R(insn->a);
			break;
			case OP_NEWARRAY:
				if(R(insn->b).i < 0) {
					chip_rt_panic(RT_ERR_NEGATIVE_SIZE, program->methods[method].name, insn->addr, R(insn->b).i, 0);
				}
				chip_rt_newarray(R(insn->b).i, insn->c, &R(insn->a));
			break;
			case OP_ALOAD: {
				slot_t  array = R(insn->b);
				int64_t index = R(insn->c).i;
				CHECK_OBJECT(array, array.ref->kind != RT_KIND_SLOTS);
				CHECK_INDEX(array.ref, index);
				R(insn->a) = array.ref->slots[index];
			}
			break;
			case OP_ASTORE: {
				slot_t  array = R(insn->b);
				int64_t index = R(insn->c).i;
				CHECK_OBJECT(array, array.ref->kind != RT_KIND_SLOTS);
				CHECK_INDEX(array.ref, index);
				array.ref->slots[index] = R(insn->a);
			}
			break;
			case OP_BALOAD: {
				slot_t  array = R(insn->b);
				int64_t index = R(insn->c).i;
				CHECK_OBJECT(array, array.ref->kind != RT_KIND_BYTES);
				CHECK_INDEX(array.ref, index);
				SET_INT(insn->a, ((uint8_t *)array.ref->slots)[index]);
			}
			break;
			case OP_BASTORE: {
				slot_t  array = R(insn->b);
				int64_t index = R(insn->c).i;
				CHECK_OBJECT(array, array.ref->kind != RT_KIND_BYTES);
				CHECK_INDEX(array.ref, index);
				((uint8_t *)array.ref->slots)[index] = (uint8_t)R(insn->a).i;
			}
			break;
			case OP_ALEN: {
				slot_t array = R(insn->b);
				CHECK_OBJECT(array, array.ref->kind == RT_KIND_OBJECT);
				SET_INT(insn->a, array.ref->count);
			}
			break;
			case OP_INSTANCEOF: {
				object_t *object = R(insn->b).is_ref ? R(insn->b).ref : NULL;
				SET_INT(insn->a, object && object->kind == RT_KIND_OBJECT && chip_is_instance(program, object->class, insn->c));
			}
			break;
			case OP_CHECKCAST: {
				object_t *object = R(insn->a).is_ref ? R(insn->a).ref : NULL;
				if(R(insn->a).i != 0 && !(object && object->kind == RT_KIND_OBJECT && chip_is_instance(program, object->class, insn->b))) {
					const char *from = !object ? "an int" : object->kind == RT_KIND_OBJECT ? program->classes[object->class].name : "an array";
					chip_rt_fail(program->methods[method].name, insn->addr, "cannot cast %s to %s", from, program->classes[insn->b].name);
				}
			}
			break;

			default:
				fprintf(stderr, "runtime error: illegal instruction %u\n", insn->op);
			return 1;
		}
	}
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
