#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "varscope.h"
#include "chip.h"

list_t varscope[8192];
int sp = 0;

void varscope_clear() {
	for(int i = 0; i < 8192; i++) {
		list_clear(&varscope[i]);
	}
}

void varscope_push() {
	sp++;
	list_clear(&varscope[sp]);
}

void varscope_pop() {
	list_clear(&varscope[sp]);
	sp--;
}

int varscope_size() {
	int size = 0;
	for(int i = 0; i <= sp; i++) {
		size += (int)list_size(&varscope[i]);
	}
	return size;
}

var_t *varscope_add(char *name, ty_t *type) {
	var_t *var = malloc(sizeof(var_t));
	var->name = strdup(name);
	var->type = type;
	var->offset = varscope_size();

	list_insert(list_end(&varscope[sp]), var);

	return var;
}

var_t *varscope_get(char *name) {
	for(int i = 0; i <= sp; i++) {
		for(list_node_t *v = list_begin(&varscope[i]); v != list_end(&varscope[i]); v = list_next(v)) {
			var_t *var = (var_t*)v;

			if(strcmp(var->name, name) == 0) {
				return var;
			}
		}
	}
	return NULL;
}