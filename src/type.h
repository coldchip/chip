#ifndef TYPE_H
#define TYPE_H

#include <stdbool.h>
#include "list.h"

typedef struct ty_t {
	list_node_t node;
	char *name;
	list_t variables;
	list_t methods;
	int size;
} ty_t;

typedef struct ty_variable_t {
	list_node_t node;
	ty_t *type;
	char *name;
	int offset;
} ty_variable_t;

typedef struct ty_method_t {
	list_node_t node;
	ty_t *type;
	char *name;
	char *signature;
} ty_method_t;

void                 type_clear();
void                 type_generic_clear();

bool                 type_compatible(ty_t *from, ty_t *to);
bool                 type_is_primitive(ty_t *type);
ty_t                  *type_get_common(ty_t *left, ty_t *right);

ty_t                  *type_insert(char *name, int size);
ty_t                  *type_generic_insert(char *name);
ty_t                  *type_get(char *name);

int                  type_size(ty_t *class);
ty_variable_t          *insert_variable(ty_t *class, char *name, ty_t *type);
ty_method_t            *insert_method(ty_t *class, char *name, char *signature, ty_t *type);
ty_variable_t          *type_get_variable(ty_t *class, char *name);
ty_method_t            *type_get_method(ty_t *class, char *name, char *signature);

#endif