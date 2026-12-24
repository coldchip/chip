#ifndef VARSCOPE_H
#define VARSCOPE_H

#include "type.h"

/*
	Local variables of the method being analyzed. Scopes nest like blocks;
	a variable's slot is its position in the stack of visible variables, so
	sibling blocks reuse slots.
*/

typedef struct var_t {
	char *name;
	ty_t *type;
	int   offset;
	int   depth;
} var_t;

void                 varscope_reset(void);
void                 varscope_push(void);
void                 varscope_pop(void);
var_t               *varscope_add(const char *name, ty_t *type);
var_t               *varscope_get(const char *name);
int                  varscope_max(void);

#endif
