#ifndef CODEGEN_H
#define CODEGEN_H

#include <stdbool.h>
#include <stdint.h>
#include "bytecode.h"
#include "parse.h"
#include "type.h"

/* an instruction before assembly; jumps refer to a label instead of an address */
typedef struct op_t {
	opcode_t  op;
	int64_t   operand;
	int       label;      /* jump target, -1 for other instructions */
} op_t;

/* the code of the method being generated */
typedef struct method_code_t {
	op_t     *ops;
	int       count;
	int       capacity;
	int      *labels;     /* label -> index of the instruction it marks */
	int       nlabels;
	int       labels_capacity;
} method_code_t;

/*
	Generates bytecode for every method reachable from the entry point.
	Methods that are never called are left out.
*/
void              codegen(ty_method_t *entry, bool optimize, chip_program_t *out);

#endif
