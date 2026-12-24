#ifndef SEMANTIC_H
#define SEMANTIC_H

#include "parse.h"

/*
	Resolves names and types and checks the program. On return every
	expression node has its type, variables have their slot, fields their
	index and calls their method; implicit conversions are explicit
	ND_CAST nodes. Errors are reported with chip_error and end the process.

	Returns the entry point, Main.main().
*/
ty_method_t        *semantic(node_t *program);

#endif
