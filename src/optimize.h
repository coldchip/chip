#ifndef OPTIMIZE_H
#define OPTIMIZE_H

#include "codegen.h"

/*
	Peephole optimizer for one method:

	- jumps to a jmp go straight to its target
	- jumps to the next instruction are removed
	- dup/store/pop sequences left by assignment statements are fused
	- unreachable instructions are removed
	- load/store/push with operands 0-5 use the short forms
*/
void              optimize_method(method_code_t *code);

#endif
