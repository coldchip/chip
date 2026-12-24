#ifndef VARSCOPE_H
#define VARSCOPE_H

#include "type.h"

typedef struct var_t {
	list_node_t node;
	char *name;
	ty_t *type;
	int offset;
} var_t;

void                 varscope_clear();
void                 varscope_push();
void                 varscope_pop();
int                  varscope_size();
var_t *                varscope_add(char *name, ty_t *type);
var_t                 *varscope_get(char *name);

#endif