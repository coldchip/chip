#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include "chip.h"
#include "optimize.h"

static bool is_jump(opcode_t op) {
	return op == OP_JMP || op == OP_JZ || op == OP_JNZ;
}

static int target_of(method_code_t *code, op_t *op) {
	return code->labels[op->label];
}

/* targeted[i] is true when some jump lands on instruction i */
static bool *find_targets(method_code_t *code) {
	bool *targeted = xcalloc(code->count + 1, sizeof(bool));
	for(int i = 0; i < code->count; i++) {
		if(is_jump(code->ops[i].op)) {
			targeted[target_of(code, &code->ops[i])] = true;
		}
	}
	return targeted;
}

/* removes the instructions with keep[i] == false and moves the labels along */
static void compact(method_code_t *code, bool *keep) {
	int *new_index = xmalloc(sizeof(int) * (code->count + 1));
	int  count     = 0;

	for(int i = 0; i < code->count; i++) {
		new_index[i] = count;
		if(keep[i]) {
			code->ops[count++] = code->ops[i];
		}
	}
	new_index[code->count] = count;

	/* a label on a removed instruction now marks the next instruction that is kept */
	for(int l = 0; l < code->nlabels; l++) {
		if(code->labels[l] >= 0) {
			code->labels[l] = new_index[code->labels[l]];
		}
	}

	code->count = count;
	free(new_index);
}

/* jump to a jmp: go to its target directly */
static bool thread_jumps(method_code_t *code) {
	bool changed = false;

	for(int i = 0; i < code->count; i++) {
		op_t *op = &code->ops[i];
		if(!is_jump(op->op)) {
			continue;
		}
		for(int hops = 0; hops < 16; hops++) {
			int target = target_of(code, op);
			if(target >= code->count || code->ops[target].op != OP_JMP || code->ops[target].label == op->label) {
				break;
			}
			op->label = code->ops[target].label;
			changed   = true;
		}
	}

	return changed;
}

/* jumps to the next instruction do nothing, except that jz/jnz still pop the condition */
static bool remove_useless_jumps(method_code_t *code) {
	bool  changed = false;
	bool *keep    = xmalloc(sizeof(bool) * (code->count + 1));

	for(int i = 0; i < code->count; i++) {
		op_t *op = &code->ops[i];
		keep[i] = true;
		if(is_jump(op->op) && target_of(code, op) == i + 1) {
			if(op->op == OP_JMP) {
				keep[i] = false;
			} else {
				op->op    = OP_POP;
				op->label = -1;
			}
			changed = true;
		}
	}

	if(changed) {
		compact(code, keep);
	}
	free(keep);
	return changed;
}

/*
	x = y; as a statement generates "y dup store x pop": the dup only kept
	the value of the assignment expression, which the pop throws away.
*/
static bool fuse_assignments(method_code_t *code) {
	bool  changed  = false;
	bool *targeted = find_targets(code);
	bool *keep     = xmalloc(sizeof(bool) * (code->count + 1));

	for(int i = 0; i < code->count; i++) {
		keep[i] = true;
	}

	for(int i = 0; i + 2 < code->count; i++) {
		op_t    *dup   = &code->ops[i];
		op_t    *store = &code->ops[i + 1];
		op_t    *pop   = &code->ops[i + 2];
		opcode_t pair;

		switch(store->op) {
			case OP_STORE:    pair = OP_DUP;    break;
			case OP_PUTFIELD: pair = OP_DUP_X1; break;
			case OP_PUTSTATIC: pair = OP_DUP;   break;
			case OP_ASTORE:
			case OP_BASTORE:  pair = OP_DUP_X2; break;
			default:          continue;
		}

		if(dup->op == pair && pop->op == OP_POP && keep[i] && !targeted[i + 1] && !targeted[i + 2]) {
			keep[i]     = false;
			keep[i + 2] = false;
			changed     = true;
			i += 2;
		}
	}

	if(changed) {
		compact(code, keep);
	}
	free(keep);
	free(targeted);
	return changed;
}

static bool remove_unreachable(method_code_t *code) {
	bool *reachable = xcalloc(code->count + 1, sizeof(bool));
	int  *worklist  = xmalloc(sizeof(int) * (code->count + 1));
	int   pending   = 0;

	if(code->count > 0) {
		reachable[0]        = true;
		worklist[pending++] = 0;
	}

	while(pending > 0) {
		int   i  = worklist[--pending];
		op_t *op = &code->ops[i];

		int successors[2];
		int nsuccessors = 0;

		if(op->op != OP_JMP && op->op != OP_RET && i + 1 < code->count) {
			successors[nsuccessors++] = i + 1;
		}
		if(is_jump(op->op)) {
			successors[nsuccessors++] = target_of(code, op);
		}

		for(int s = 0; s < nsuccessors; s++) {
			if(successors[s] < code->count && !reachable[successors[s]]) {
				reachable[successors[s]] = true;
				worklist[pending++]      = successors[s];
			}
		}
	}

	bool changed = false;
	for(int i = 0; i < code->count; i++) {
		if(!reachable[i]) {
			changed = true;
		}
	}

	if(changed) {
		compact(code, reachable);
	}
	free(reachable);
	free(worklist);
	return changed;
}

static void use_short_forms(method_code_t *code) {
	for(int i = 0; i < code->count; i++) {
		op_t *op = &code->ops[i];
		if(op->operand < 0 || op->operand > 5) {
			continue;
		}
		switch(op->op) {
			case OP_LOAD:  op->op = (opcode_t)(OP_LOAD_0 + op->operand);  break;
			case OP_STORE: op->op = (opcode_t)(OP_STORE_0 + op->operand); break;
			case OP_PUSH:  op->op = (opcode_t)(OP_PUSH_0 + op->operand);  break;
			default:       continue;
		}
		op->operand = 0;
	}
}

void optimize_method(method_code_t *code) {
	bool changed = true;

	for(int round = 0; changed && round < 8; round++) {
		changed = false;
		changed |= thread_jumps(code);
		changed |= remove_unreachable(code);
		changed |= remove_useless_jumps(code);
		changed |= fuse_assignments(code);
	}

	use_short_forms(code);
}
