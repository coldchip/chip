#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include "type.h"
#include "chip.h"

list_t types;
list_t generics;

void type_clear() {
	list_clear(&types);

	/* built-in types */
	ty_t *int_type = type_insert("int", 8);
	insert_variable(int_type, "count", int_type);
	ty_t *char_type = type_insert("char", 1);
	insert_variable(char_type, "count", int_type);
	type_insert("float", 8);
	type_insert("void", 8);
}

void type_generic_clear() {
	list_clear(&generics);
}

bool type_compatible(ty_t *from, ty_t *to) {
	if(from == to) {
		return true;
	}
	if(type_is_primitive(from) && type_is_primitive(to) && type_get_common(from, to) == to) {
		return true;
	}

	return false;
}

bool type_is_primitive(ty_t *type) {
	return type == type_get("float") || type == type_get("int") || type == type_get("char");
}

ty_t *type_get_common(ty_t *left, ty_t *right) {
	ty_t *ty_float = type_get("float");
	ty_t *ty_int   = type_get("int");
	ty_t *ty_char  = type_get("char");

	if(left == ty_float || right == ty_float) {
		return ty_float;
	}
	if(left == ty_int || right == ty_int) {
		return ty_int;
	}
	if(left == ty_char || right == ty_char) {
		return ty_char;
	}
	return NULL;
}

ty_t *type_insert(char *name, int size) {
	ty_t *type = malloc(sizeof(ty_t));
	type->name = strdup(name);
	type->size = size;
	list_clear(&type->variables);
	list_clear(&type->methods);

	list_insert(list_end(&types), type);

	return type;
}

ty_t *type_generic_insert(char *name) {
	ty_t *type = malloc(sizeof(ty_t));
	type->name = strdup(name);

	list_insert(list_end(&generics), type);

	return type;
}

ty_t *type_get(char *name) {
	for(list_node_t *i = list_begin(&types); i != list_end(&types); i = list_next(i)) {
		ty_t *ty = (ty_t*)i;

		if(strcmp(ty->name, name) == 0) {
			return ty;
		}
	}
	return NULL;
}

int type_size(ty_t *class) {
	return (int)list_size(&class->variables);
}

ty_variable_t *insert_variable(ty_t *class, char *name, ty_t *type) {
	ty_variable_t *variable = malloc(sizeof(ty_method_t));
	variable->type = type;
	variable->name = strdup(name);
	variable->offset = type_size(class);

	list_insert(list_end(&class->variables), variable);
	return variable;
}

ty_method_t *insert_method(ty_t *class, char *name, char *signature, ty_t *type) {
	ty_method_t *method = malloc(sizeof(ty_method_t));
	method->type = type;
	method->name = strdup(name);
	method->signature = strdup(signature);

	list_insert(list_end(&class->methods), method);
	return method;
}

ty_variable_t *type_get_variable(ty_t *class, char *name) {
	for(list_node_t *i = list_begin(&class->variables); i != list_end(&class->variables); i = list_next(i)) {
		ty_variable_t *variable = (ty_variable_t*)i;

		if(strcmp(variable->name, name) == 0) {
			return variable;
		}
	}
	return NULL;
}

ty_method_t *type_get_method(ty_t *class, char *name, char *signature) {
	for(list_node_t *i = list_begin(&class->methods); i != list_end(&class->methods); i = list_next(i)) {
		ty_method_t *method = (ty_method_t*)i;

		if(strcmp(method->name, name) == 0 && strcmp(method->signature, signature) == 0) {
			return method;
		}
	}
	return NULL;
}