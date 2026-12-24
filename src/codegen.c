#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "chip.h"
#include "bytecode.h"
#include "codegen.h"
#include "optimize.h"
#include "semantic.h"

/*
	Chip code generator: walks the checked syntax tree and emits bytecode,
	one method at a time. A method is generated the first time a call to it
	is generated, starting from Main.main(), so unused library methods do
	not end up in the program. A virtual call also generates the methods
	overriding the one it names.
*/

typedef struct loop_t {
	int break_label;
	int continue_label;
} loop_t;

static method_code_t    code;

static ty_method_t    **methods          = NULL;
static int              nmethods         = 0;
static int              methods_capacity = 0;

static chip_constant_t *constants           = NULL;
static uint32_t         nconstants          = 0;
static uint32_t         constants_capacity  = 0;

static uint8_t         *bytes          = NULL;
static uint32_t         bytes_size     = 0;
static uint32_t         bytes_capacity = 0;

static loop_t          *loops          = NULL;
static int              nloops         = 0;
static int              loops_capacity = 0;

static ty_t           **classes        = NULL;   /* the class table, see semantic_classes() */
static int              nclasses       = 0;
static ty_t            *current_class  = NULL;   /* class of the method being generated */

static void gen_expr(node_t *node);
static void gen_stmt(node_t *node);

/*
	emitting
*/

static op_t *emit_op(opcode_t op, int64_t operand) {
	if(code.count == code.capacity) {
		code.capacity = code.capacity ? code.capacity * 2 : 256;
		code.ops = xrealloc(code.ops, sizeof(op_t) * code.capacity);
	}
	op_t *ins = &code.ops[code.count++];
	ins->op      = op;
	ins->operand = operand;
	ins->label   = -1;
	return ins;
}

static void emit(opcode_t op) {
	emit_op(op, 0);
}

static int new_label(void) {
	if(code.nlabels == code.labels_capacity) {
		code.labels_capacity = code.labels_capacity ? code.labels_capacity * 2 : 64;
		code.labels = xrealloc(code.labels, sizeof(int) * code.labels_capacity);
	}
	code.labels[code.nlabels] = -1;
	return code.nlabels++;
}

static void place_label(int label) {
	code.labels[label] = code.count;
}

static void emit_jump(opcode_t op, int label) {
	emit_op(op, 0)->label = label;
}

static int method_index(ty_method_t *method) {
	if(method->index < 0) {
		if(nmethods == methods_capacity) {
			methods_capacity = methods_capacity ? methods_capacity * 2 : 64;
			methods = xrealloc(methods, sizeof(ty_method_t *) * methods_capacity);
		}
		method->index = nmethods;
		methods[nmethods++] = method;
	}
	return method->index;
}

/*
	A call on an object whose class is 'class' needs the vtable when a
	class below it overrides the method; it then generates the overriding
	methods too.
*/
static void emit_call(ty_t *class, ty_method_t *method, bool direct) {
	class = type_base(class);

	bool overridden = false;
	for(int d = class->id + 1; !direct && method->vslot >= 0 && d <= class->last; d++) {
		overridden = overridden || type_find_exact(classes[d], method->name, method->params, method->nparams);
	}
	if(!overridden) {
		emit_op(OP_CALL, method_index(method));
		return;
	}

	emit_op(OP_CALLVIRT, method_index(method));
	for(int d = class->id + 1; d <= class->last; d++) {
		ty_method_t *override = type_find_exact(classes[d], method->name, method->params, method->nparams);
		if(override) {
			method_index(override);
		}
	}
}

static uint32_t constant_index(const char *data, int length) {
	for(uint32_t i = 0; i < nconstants; i++) {
		if(constants[i].length == (uint32_t)length && memcmp(constants[i].data, data, length) == 0) {
			return i;
		}
	}

	if(nconstants == constants_capacity) {
		constants_capacity = constants_capacity ? constants_capacity * 2 : 64;
		constants = xrealloc(constants, sizeof(chip_constant_t) * constants_capacity);
	}

	chip_constant_t *constant = &constants[nconstants];
	constant->length = (uint32_t)length;
	constant->data   = xmalloc(length + 1);
	memcpy(constant->data, data, length);
	constant->data[length] = '\0';

	return nconstants++;
}

/*
	conversions and operators
*/

static bool is_byte_array(ty_t *array) {
	return array->element->kind == TY_CHAR;
}

static void gen_convert(ty_t *from, ty_t *to) {
	if(from == to) {
		return;
	}
	switch(to->kind) {
		case TY_FLOAT: {
			if(type_is_integer(from)) {
				emit(OP_I2F);
			}
		}
		break;
		case TY_INT: {
			if(from->kind == TY_FLOAT) {
				emit(OP_F2I);
			} else if(type_is_reference(from)) {
				emit(OP_R2I);
			}
		}
		break;
		case TY_CHAR: {
			if(from->kind == TY_FLOAT) {
				emit(OP_F2I);
			}
			emit(OP_I2C);
		}
		break;
		default:
			/* null to a reference type, nothing to do */
		break;
	}
}

static void gen_binop(node_type_t type, ty_t *ty) {
	bool f = ty->kind == TY_FLOAT;

	switch(type) {
		case ND_ADD:    emit(f ? OP_FADD : OP_ADD); break;
		case ND_SUB:    emit(f ? OP_FSUB : OP_SUB); break;
		case ND_MUL:    emit(f ? OP_FMUL : OP_MUL); break;
		case ND_DIV:    emit(f ? OP_FDIV : OP_DIV); break;
		case ND_MOD:    emit(f ? OP_FMOD : OP_MOD); break;
		case ND_BITAND: emit(OP_AND); break;
		case ND_BITOR:  emit(OP_OR);  break;
		case ND_BITXOR: emit(OP_XOR); break;
		case ND_SHL:    emit(OP_SHL); break;
		case ND_SHR:    emit(OP_SHR); break;
		case ND_EQ:     emit(f ? OP_FEQ : OP_EQ); break;
		case ND_NE:     emit(f ? OP_FNE : OP_NE); break;
		case ND_LT:     emit(f ? OP_FLT : OP_LT); break;
		case ND_LE:     emit(f ? OP_FLE : OP_LE); break;
		case ND_GT:     emit(f ? OP_FGT : OP_GT); break;
		case ND_GE:     emit(f ? OP_FGE : OP_GE); break;
		default: {
			chip_error(NULL, 0, "internal error: no instruction for operator %d", type);
		}
	}
}

/*
	conditions: jump to 'label' when the condition is 'when'. && || and !
	become jumps instead of 0/1 values.
*/
static void gen_jump(node_t *node, int label, bool when) {
	switch(node->type) {
		case ND_NOT: {
			gen_jump(node->body, label, !when);
		}
		return;
		case ND_AND: {
			if(when) {
				int skip = new_label();
				gen_jump(node->left, skip, false);
				gen_jump(node->right, label, true);
				place_label(skip);
			} else {
				gen_jump(node->left, label, false);
				gen_jump(node->right, label, false);
			}
		}
		return;
		case ND_OR: {
			if(when) {
				gen_jump(node->left, label, true);
				gen_jump(node->right, label, true);
			} else {
				int skip = new_label();
				gen_jump(node->left, skip, true);
				gen_jump(node->right, label, false);
				place_label(skip);
			}
		}
		return;
		case ND_NUMBER: {
			if((node->value != 0) == when) {
				emit_jump(OP_JMP, label);
			}
		}
		return;
		default: {
			gen_expr(node);
			emit_jump(when ? OP_JNZ : OP_JZ, label);
		}
		return;
	}
}

/*
	assignments
*/

/* pushes what a store to 'target' needs below the value: the object, or the array and index */
static void gen_target(node_t *target) {
	switch(target->type) {
		case ND_MEMBER: {
			if(!target->is_static) {
				gen_expr(target->body);
			}
		}
		break;
		case ND_INDEX: {
			gen_expr(target->body);
			gen_expr(target->index);
		}
		break;
		default:
		break;
	}
}

/* copies the value on top of the stack below the target's operands */
static void gen_dup_under_target(node_t *target) {
	switch(target->type) {
		case ND_MEMBER: emit(target->is_static ? OP_DUP : OP_DUP_X1); break;
		case ND_INDEX:  emit(OP_DUP_X2); break;
		default:        emit(OP_DUP);    break;
	}
}

/* stores the value on top of the stack, the target's operands are below it */
static void gen_store(node_t *target) {
	switch(target->type) {
		case ND_VARIABLE: {
			emit_op(OP_STORE, target->offset);
		}
		break;
		case ND_MEMBER: {
			emit_op(target->is_static ? OP_PUTSTATIC : OP_PUTFIELD, target->offset);
		}
		break;
		case ND_INDEX: {
			emit(is_byte_array(target->body->ty) ? OP_BASTORE : OP_ASTORE);
		}
		break;
		default: {
			chip_error(NULL, 0, "internal error: store to node %d", target->type);
		}
	}
}

static void gen_assign(node_t *node) {
	gen_target(node->left);
	gen_expr(node->right);
	gen_dup_under_target(node->left);
	gen_store(node->left);
}

/*
	x op= y, ++x, x++: the target's object and index are evaluated once

	    a[i] += y    a i dup2 aload y add dup_x2 astore
	    a[i]++       a i dup2 aload dup_x2 push_1 add astore
*/
static void gen_compound(node_t *node) {
	node_t *target = node->left;
	ty_t   *ty     = target->ty;

	gen_target(target);
	switch(target->type) {
		case ND_VARIABLE: {
			emit_op(OP_LOAD, target->offset);
		}
		break;
		case ND_MEMBER: {
			if(target->is_static) {
				emit_op(OP_GETSTATIC, target->offset);
			} else {
				emit(OP_DUP);
				emit_op(OP_GETFIELD, target->offset);
			}
		}
		break;
		case ND_INDEX: {
			emit(OP_DUP2);
			emit(is_byte_array(target->body->ty) ? OP_BALOAD : OP_ALOAD);
		}
		break;
		default:
		break;
	}

	if(node->postfix) {
		gen_dup_under_target(target);
	}

	if(node->method) {
		/* operator method, e.g. String.operator+ */
		gen_expr(node->right);
		emit_call(target->ty, node->method, false);
		gen_convert(node->method->type, ty);
	} else {
		ty_t *common = node->right->ty;
		gen_convert(ty, common);
		gen_expr(node->right);
		gen_binop(node->op, common);
		gen_convert(common, ty);
	}

	if(!node->postfix) {
		gen_dup_under_target(target);
	}

	gen_store(target);
}

/*
	expressions, each pushes exactly one value
*/

static void gen_args(node_t *args) {
	for(list_node_t *a = list_begin(&args->bodylist); a != list_end(&args->bodylist); a = list_next(a)) {
		gen_expr((node_t *)a);
	}
}

static void gen_expr(node_t *node) {
	switch(node->type) {
		case ND_NUMBER:
		case ND_CHAR: {
			emit_op(OP_PUSH, node->value);
		}
		break;
		case ND_FLOAT: {
			int64_t bits;
			memcpy(&bits, &node->fvalue, sizeof(bits));
			emit_op(OP_FPUSH, bits);
		}
		break;
		case ND_STRING: {
			emit_op(OP_LDC, constant_index(node->token->data, node->token->length));
		}
		break;
		case ND_NULL: {
			emit_op(OP_PUSH, 0);
		}
		break;
		case ND_VARIABLE: {
			emit_op(OP_LOAD, node->offset);
		}
		break;
		case ND_ASSIGN: {
			gen_assign(node);
		}
		break;
		case ND_COMPOUND: {
			gen_compound(node);
		}
		break;
		case ND_TERNARY: {
			int alternate = new_label();
			int end       = new_label();
			gen_jump(node->condition, alternate, false);
			gen_expr(node->left);
			emit_jump(OP_JMP, end);
			place_label(alternate);
			gen_expr(node->right);
			place_label(end);
		}
		break;
		case ND_AND:
		case ND_OR: {
			int is_false = new_label();
			int end      = new_label();
			gen_jump(node, is_false, false);
			emit_op(OP_PUSH, 1);
			emit_jump(OP_JMP, end);
			place_label(is_false);
			emit_op(OP_PUSH, 0);
			place_label(end);
		}
		break;
		case ND_NOT: {
			gen_expr(node->body);
			emit_op(OP_PUSH, 0);
			emit(OP_EQ);
		}
		break;
		case ND_EQ:
		case ND_NE:
		case ND_LT:
		case ND_LE:
		case ND_GT:
		case ND_GE: {
			gen_expr(node->left);
			gen_expr(node->right);
			gen_binop(node->type, node->left->ty);
		}
		break;
		case ND_ADD:
		case ND_SUB:
		case ND_MUL:
		case ND_DIV:
		case ND_MOD:
		case ND_BITAND:
		case ND_BITOR:
		case ND_BITXOR:
		case ND_SHL:
		case ND_SHR: {
			gen_expr(node->left);
			gen_expr(node->right);
			gen_binop(node->type, node->ty);
		}
		break;
		case ND_NEG: {
			gen_expr(node->body);
			emit(node->ty->kind == TY_FLOAT ? OP_FNEG : OP_NEG);
		}
		break;
		case ND_BITNOT: {
			gen_expr(node->body);
			emit(OP_NOT);
		}
		break;
		case ND_CAST: {
			gen_expr(node->body);
			if(node->body->ty->kind == TY_CLASS && node->ty->kind == TY_CLASS && node->body->ty != node->ty &&
			   type_is_subclass(node->ty, node->body->ty)) {
				/* down the class hierarchy */
				emit_op(OP_CHECKCAST, node->ty->id);
			} else {
				gen_convert(node->body->ty, node->ty);
			}
		}
		break;
		case ND_INSTANCEOF: {
			gen_expr(node->left);
			emit_op(OP_INSTANCEOF, node->data_type->ty->id);
		}
		break;
		case ND_MEMBER: {
			if(node->is_static) {
				emit_op(OP_GETSTATIC, node->offset);
				break;
			}
			gen_expr(node->body);
			if(node->body->ty->kind == TY_ARRAY) {
				emit(OP_ALEN);
			} else {
				emit_op(OP_GETFIELD, node->offset);
			}
		}
		break;
		case ND_INDEX: {
			gen_expr(node->body);
			gen_expr(node->index);
			emit(is_byte_array(node->body->ty) ? OP_BALOAD : OP_ALOAD);
		}
		break;
		case ND_CALL: {
			ty_t *class;
			bool  direct = false;
			if(!node->body) {
				emit_op(OP_LOAD, 0);        /* foo() is this.foo() */
				class = current_class;
			} else if(node->body->type == ND_SUPER) {
				if(!node->method) {
					emit_op(OP_PUSH, 0);    /* super() when no parent has a constructor */
					break;
				}
				emit_op(OP_LOAD, 0);        /* super.foo() and super(): this, without virtual dispatch */
				class  = current_class;
				direct = true;
			} else if(node->body->is_class) {
				emit_op(OP_PUSH, 0);        /* Console.write(): no object, this is null */
				class  = node->body->ty;
				direct = true;
			} else {
				gen_expr(node->body);
				class = node->body->ty;
			}
			gen_args(node->args);
			emit_call(class, node->method, direct);
		}
		break;
		case ND_NEW: {
			/* List<String> objects are List objects */
			emit_op(OP_NEW, type_base(node->ty)->id);
			if(node->method) {
				emit(OP_DUP);
				gen_args(node->args);
				emit_op(OP_CALL, method_index(node->method));
				emit(OP_POP);
			}
		}
		break;
		case ND_NEWARRAY: {
			gen_expr(node->args);
			emit_op(OP_NEWARRAY, is_byte_array(node->ty) ? ARRAY_BYTES : ARRAY_SLOTS);
		}
		break;
		case ND_SYSCALL: {
			gen_args(node->args);
			emit_op(OP_SYSCALL, node->value);
		}
		break;
		default: {
			chip_error(NULL, 0, "internal error: unexpected node %d in codegen", node->type);
		}
	}
}

/*
	statements
*/

static void push_loop(int break_label, int continue_label) {
	if(nloops == loops_capacity) {
		loops_capacity = loops_capacity ? loops_capacity * 2 : 16;
		loops = xrealloc(loops, sizeof(loop_t) * loops_capacity);
	}
	loops[nloops].break_label    = break_label;
	loops[nloops].continue_label = continue_label;
	nloops++;
}

static void gen_stmt(node_t *node) {
	switch(node->type) {
		case ND_BLOCK: {
			for(list_node_t *s = list_begin(&node->bodylist); s != list_end(&node->bodylist); s = list_next(s)) {
				gen_stmt((node_t *)s);
			}
		}
		break;
		case ND_DECL: {
			/* variables without an initializer start as 0, 0.0 or null */
			if(node->body) {
				gen_expr(node->body);
			} else {
				emit_op(OP_PUSH, 0);
			}
			emit_op(OP_STORE, node->offset);
		}
		break;
		case ND_EXPR: {
			/* x++ whose value is thrown away is the cheaper ++x */
			if(node->body->type == ND_COMPOUND) {
				node->body->postfix = false;
			}
			gen_expr(node->body);
			emit(OP_POP);
		}
		break;
		case ND_IF: {
			int alternate = new_label();
			gen_jump(node->condition, alternate, false);
			gen_stmt(node->body);
			if(node->alternate) {
				int end = new_label();
				emit_jump(OP_JMP, end);
				place_label(alternate);
				gen_stmt(node->alternate);
				place_label(end);
			} else {
				place_label(alternate);
			}
		}
		break;
		case ND_WHILE: {
			/* the condition is at the bottom, so each iteration takes one jump */
			int body  = new_label();
			int check = new_label();
			int end   = new_label();

			emit_jump(OP_JMP, check);
			place_label(body);
			push_loop(end, check);
			gen_stmt(node->body);
			nloops--;
			place_label(check);
			gen_jump(node->condition, body, true);
			place_label(end);
		}
		break;
		case ND_DO: {
			int body  = new_label();
			int check = new_label();
			int end   = new_label();

			place_label(body);
			push_loop(end, check);
			gen_stmt(node->body);
			nloops--;
			place_label(check);
			gen_jump(node->condition, body, true);
			place_label(end);
		}
		break;
		case ND_FOR: {
			int body      = new_label();
			int increment = new_label();
			int check     = new_label();
			int end       = new_label();

			if(node->init) {
				gen_stmt(node->init);
			}
			emit_jump(OP_JMP, check);
			place_label(body);
			push_loop(end, increment);
			gen_stmt(node->body);
			nloops--;
			place_label(increment);
			if(node->increment) {
				if(node->increment->type == ND_COMPOUND) {
					node->increment->postfix = false;
				}
				gen_expr(node->increment);
				emit(OP_POP);
			}
			place_label(check);
			if(node->condition) {
				gen_jump(node->condition, body, true);
			} else {
				emit_jump(OP_JMP, body);
			}
			place_label(end);
		}
		break;
		case ND_SWITCH: {
			/*
				    <x> dup push 1 eq jnz L1 dup push 2 eq jnz L2 pop jmp Ldefault
				L1: pop <case 1> jmp end
				L2: pop <case 2> jmp end
				Ldefault: <default>
				end:
			*/
			int  ncases  = (int)list_size(&node->bodylist);
			int *labels  = xmalloc(sizeof(int) * (ncases + 1));
			int  end     = new_label();
			int  missing = end;
			int  i       = 0;

			gen_expr(node->condition);
			for(list_node_t *c = list_begin(&node->bodylist); c != list_end(&node->bodylist); c = list_next(c), i++) {
				node_t *label = (node_t *)c;
				labels[i] = new_label();
				if(list_empty(&label->args->bodylist)) {
					missing = labels[i];
				}
				for(list_node_t *v = list_begin(&label->args->bodylist); v != list_end(&label->args->bodylist); v = list_next(v)) {
					emit(OP_DUP);
					emit_op(OP_PUSH, ((node_t *)v)->value);
					emit(OP_EQ);
					emit_jump(OP_JNZ, labels[i]);
				}
			}
			emit(OP_POP);
			emit_jump(OP_JMP, missing);

			/* break leaves the switch, continue still goes to the enclosing loop */
			push_loop(end, nloops > 0 ? loops[nloops - 1].continue_label : -1);
			i = 0;
			for(list_node_t *c = list_begin(&node->bodylist); c != list_end(&node->bodylist); c = list_next(c), i++) {
				node_t *label = (node_t *)c;
				place_label(labels[i]);
				if(!list_empty(&label->args->bodylist)) {
					emit(OP_POP);
				}
				gen_stmt(label->body);
				emit_jump(OP_JMP, end);
			}
			nloops--;
			place_label(end);
			free(labels);
		}
		break;
		case ND_BREAK: {
			emit_jump(OP_JMP, loops[nloops - 1].break_label);
		}
		break;
		case ND_CONTINUE: {
			emit_jump(OP_JMP, loops[nloops - 1].continue_label);
		}
		break;
		case ND_RETURN: {
			if(node->body) {
				gen_expr(node->body);
			} else {
				emit_op(OP_PUSH, 0);
			}
			emit(OP_RET);
		}
		break;
		default: {
			chip_error(NULL, 0, "internal error: unexpected node %d in statement", node->type);
		}
	}
}

/*
	assembly: jump operands are byte offsets, and their size depends on
	the offsets. Sizes start at the minimum and only grow, so the loop ends
	with every jump encoded in exactly the bytes it needs.
*/

static void append_bytes(const uint8_t *data, uint32_t length) {
	while(bytes_size + length > bytes_capacity) {
		bytes_capacity = bytes_capacity ? bytes_capacity * 2 : 4096;
		bytes = xrealloc(bytes, bytes_capacity);
	}
	memcpy(bytes + bytes_size, data, length);
	bytes_size += length;
}

static uint32_t assemble(void) {
	uint32_t *addr = xmalloc(sizeof(uint32_t) * (code.count + 1));
	uint32_t *size = xmalloc(sizeof(uint32_t) * (code.count + 1));

	for(int i = 0; i < code.count; i++) {
		op_t *op = &code.ops[i];
		size[i] = 1;
		if(chip_opcodes[op->op].has_operand) {
			size[i] += op->label >= 0 ? 1 : (uint32_t)leb128_size(op->operand);
		}
	}

	bool changed = true;
	while(changed) {
		changed = false;

		uint32_t at = 0;
		for(int i = 0; i < code.count; i++) {
			addr[i] = at;
			at += size[i];
		}
		addr[code.count] = at;

		for(int i = 0; i < code.count; i++) {
			op_t *op = &code.ops[i];
			if(op->label < 0) {
				continue;
			}
			op->operand = addr[code.labels[op->label]];
			uint32_t needed = 1 + (uint32_t)leb128_size(op->operand);
			if(needed > size[i]) {
				size[i] = needed;
				changed = true;
			}
		}
	}

	uint32_t start = bytes_size;

	for(int i = 0; i < code.count; i++) {
		op_t    *op = &code.ops[i];
		uint8_t  encoded[11];
		int      n = 0;

		encoded[n++] = (uint8_t)op->op;
		if(chip_opcodes[op->op].has_operand) {
			n += leb128_encode(encoded + n, op->operand);
		}
		append_bytes(encoded, (uint32_t)n);
	}

	free(addr);
	free(size);

	return bytes_size - start;
}

static void gen_method(ty_method_t *method, bool optimize, chip_method_t *out) {
	node_t *decl = method->decl;

	code.count    = 0;
	code.nlabels  = 0;
	nloops        = 0;
	current_class = method->owner;

	/* a constructor that does not start with super(...) runs the parent's constructor without parameters */
	if(method->super_call) {
		emit_op(OP_LOAD, 0);
		emit_op(OP_CALL, method_index(method->super_call));
		emit(OP_POP);
	}

	gen_stmt(decl->body);

	/* falling off the end returns 0, 0.0 or null */
	emit_op(OP_PUSH, 0);
	emit(OP_RET);

	if(optimize) {
		optimize_method(&code);
	}

	out->name        = xstrdup(method->signature);
	out->code_offset = bytes_size;
	out->code_size   = assemble();
	out->nparams     = (uint32_t)method->nparams + 1;
	out->nlocals     = (uint32_t)method->nlocals;
	out->vslot       = method->vslot >= 0 ? (uint32_t)method->vslot : CHIP_NONE;
}

/* the method a class's vtable has at a slot: the nearest one declared on the way up, if it was generated */
static uint32_t vtable_entry(ty_t *class, int slot) {
	for(; class; class = class->parent) {
		for(list_node_t *m = list_begin(&class->methods); m != list_end(&class->methods); m = list_next(m)) {
			ty_method_t *method = (ty_method_t *)m;
			if(method->vslot == slot) {
				return method->index >= 0 ? (uint32_t)method->index : CHIP_NONE;
			}
		}
	}
	return CHIP_NONE;
}

static chip_class_t *gen_classes(void) {
	chip_class_t *table = xcalloc(nclasses + 1, sizeof(chip_class_t));
	for(int c = 0; c < nclasses; c++) {
		ty_t *class = classes[c];
		table[c].name    = xstrdup(class->name);
		table[c].parent  = class->parent ? (uint32_t)class->parent->id : CHIP_NONE;
		table[c].nfields = (uint32_t)class->nfields;
		table[c].nvtable = (uint32_t)class->vsize;
		table[c].vtable  = xmalloc(sizeof(uint32_t) * (class->vsize + 1));
		for(int slot = 0; slot < class->vsize; slot++) {
			table[c].vtable[slot] = vtable_entry(class, slot);
		}
	}
	return table;
}

void codegen(ty_method_t *entry, bool optimize, chip_program_t *out) {
	chip_method_t *program_methods = NULL;
	int            generated       = 0;

	classes = semantic_classes(&nclasses);
	method_index(entry);

	/* generating a method can add the methods it calls to the list */
	while(generated < nmethods) {
		program_methods = xrealloc(program_methods, sizeof(chip_method_t) * nmethods);
		gen_method(methods[generated], optimize, &program_methods[generated]);
		generated++;
	}

	memset(out, 0, sizeof(*out));
	out->entry      = (uint32_t)entry->index;
	out->nmethods   = (uint32_t)nmethods;
	out->methods    = program_methods;
	out->nconstants = nconstants;
	out->constants  = constants;
	out->nclasses   = (uint32_t)nclasses;
	out->classes    = gen_classes();
	out->nstatics   = (uint32_t)semantic_nstatics();
	out->code_size  = bytes_size;
	out->code       = bytes;
}
