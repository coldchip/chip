#include <string.h>
#include <stdlib.h>
#include "chip.h"
#include "varscope.h"

static var_t *vars     = NULL;
static int    count    = 0;
static int    capacity = 0;
static int    depth    = 0;
static int    max      = 0;

void varscope_reset(void) {
	for(int i = 0; i < count; i++) {
		free(vars[i].name);
	}
	count = 0;
	depth = 0;
	max   = 0;
}

void varscope_push(void) {
	depth++;
}

void varscope_pop(void) {
	while(count > 0 && vars[count - 1].depth == depth) {
		free(vars[--count].name);
	}
	depth--;
}

var_t *varscope_add(const char *name, ty_t *type) {
	if(count == capacity) {
		capacity = capacity ? capacity * 2 : 64;
		vars = xrealloc(vars, sizeof(var_t) * capacity);
	}

	var_t *var = &vars[count];
	var->name   = xstrdup(name);
	var->type   = type;
	var->offset = count;
	var->depth  = depth;

	count++;
	if(count > max) {
		max = count;
	}

	return var;
}

var_t *varscope_get(const char *name) {
	for(int i = count - 1; i >= 0; i--) {
		if(strcmp(vars[i].name, name) == 0) {
			return &vars[i];
		}
	}
	return NULL;
}

int varscope_max(void) {
	return max;
}
