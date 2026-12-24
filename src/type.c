#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <limits.h>
#include "chip.h"
#include "type.h"

static list_t types;
static ty_t  *builtins[TY_ARRAY + 1];

static ty_t *new_type(ty_kind_t kind, const char *name) {
	ty_t *type = xcalloc(1, sizeof(ty_t));
	type->kind = kind;
	type->name = xstrdup(name);
	list_clear(&type->variables);
	list_clear(&type->methods);
	return type;
}

void type_init(void) {
	list_clear(&types);

	const struct { ty_kind_t kind; const char *name; } table[] = {
		{ TY_VOID, "void" }, { TY_INT, "int" }, { TY_CHAR, "char" }, { TY_FLOAT, "float" },
	};

	for(size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
		builtins[table[i].kind] = new_type(table[i].kind, table[i].name);
		list_insert(list_end(&types), builtins[table[i].kind]);
	}

	/* not in the list, so no program can name it */
	builtins[TY_NULL] = new_type(TY_NULL, "null");
}

ty_t *type_builtin(ty_kind_t kind) {
	return builtins[kind];
}

ty_t *type_get(const char *name) {
	for(list_node_t *i = list_begin(&types); i != list_end(&types); i = list_next(i)) {
		ty_t *type = (ty_t *)i;
		if(strcmp(type->name, name) == 0) {
			return type;
		}
	}
	return NULL;
}

ty_t *type_insert_class(const char *name, token_t *token) {
	ty_t *type = new_type(TY_CLASS, name);
	type->token = token;
	list_insert(list_end(&types), type);
	return type;
}

ty_t *type_array_of(ty_t *element) {
	if(!element->array_of) {
		size_t length = strlen(element->name);
		char  *name   = xmalloc(length + 3);
		memcpy(name, element->name, length);
		memcpy(name + length, "[]", 3);

		ty_t *array = new_type(TY_ARRAY, name);
		array->element    = element;
		element->array_of = array;
		free(name);
	}
	return element->array_of;
}

bool type_is_numeric(ty_t *type) {
	return type->kind == TY_INT || type->kind == TY_CHAR || type->kind == TY_FLOAT;
}

bool type_is_integer(ty_t *type) {
	return type->kind == TY_INT || type->kind == TY_CHAR;
}

bool type_is_reference(ty_t *type) {
	return type->kind == TY_CLASS || type->kind == TY_ARRAY || type->kind == TY_NULL;
}

/* rank for numeric promotion: char < int < float */
static int numeric_rank(ty_t *type) {
	switch(type->kind) {
		case TY_CHAR:  return 1;
		case TY_INT:   return 2;
		case TY_FLOAT: return 3;
		default:       return 0;
	}
}

/*
	type both operands of a binary operator convert to, NULL if none.
	Numbers promote to the wider type, references only meet their own
	type or null.
*/
ty_t *type_common(ty_t *left, ty_t *right) {
	if(type_is_numeric(left) && type_is_numeric(right)) {
		return numeric_rank(left) >= numeric_rank(right) ? left : right;
	}
	if(type_is_reference(left) && type_is_reference(right)) {
		if(left == right) {
			return left;
		}
		if(left->kind == TY_NULL) {
			return right;
		}
		if(right->kind == TY_NULL) {
			return left;
		}
	}
	return NULL;
}

/*
	implicit conversions: char -> int -> float widening, and null to any
	reference type. Narrowing needs an explicit cast.
*/
bool type_assignable(ty_t *from, ty_t *to) {
	return type_conversion_cost(from, to) >= 0;
}

/* 0 for the same type, > 0 for an implicit conversion, -1 if there is none */
int type_conversion_cost(ty_t *from, ty_t *to) {
	if(from == to) {
		return 0;
	}
	if(type_is_numeric(from) && type_is_numeric(to) && numeric_rank(from) < numeric_rank(to)) {
		return numeric_rank(to) - numeric_rank(from);
	}
	if(from->kind == TY_NULL && type_is_reference(to)) {
		return 1;
	}
	return -1;
}

ty_variable_t *type_insert_variable(ty_t *class, const char *name, ty_t *type) {
	ty_variable_t *variable = xcalloc(1, sizeof(ty_variable_t));
	variable->type   = type;
	variable->name   = xstrdup(name);
	variable->offset = class->nfields++;

	list_insert(list_end(&class->variables), variable);
	return variable;
}

ty_variable_t *type_get_variable(ty_t *class, const char *name) {
	for(list_node_t *i = list_begin(&class->variables); i != list_end(&class->variables); i = list_next(i)) {
		ty_variable_t *variable = (ty_variable_t *)i;
		if(strcmp(variable->name, name) == 0) {
			return variable;
		}
	}
	return NULL;
}

char *type_signature(const char *prefix, const char *name, ty_t **types, int count) {
	size_t length = strlen(prefix) + strlen(name) + 3;
	for(int i = 0; i < count; i++) {
		length += strlen(types[i]->name) + 1;
	}

	char *signature = xmalloc(length);
	char *p         = signature;

	p += sprintf(p, "%s%s(", prefix, name);
	for(int i = 0; i < count; i++) {
		p += sprintf(p, i ? ",%s" : "%s", types[i]->name);
	}
	strcpy(p, ")");

	return signature;
}

ty_method_t *type_insert_method(ty_t *class, const char *name, ty_t **params, int nparams, ty_t *type, token_t *token) {
	ty_method_t *method = xcalloc(1, sizeof(ty_method_t));
	char        *prefix = xmalloc(strlen(class->name) + 2);

	sprintf(prefix, "%s.", class->name);

	method->owner     = class;
	method->name      = xstrdup(name);
	method->type      = type;
	method->params    = params;
	method->nparams   = nparams;
	method->signature = type_signature(prefix, name, params, nparams);
	method->token     = token;
	method->index     = -1;

	free(prefix);

	list_insert(list_end(&class->methods), method);
	return method;
}

ty_method_t *type_find_exact(ty_t *class, const char *name, ty_t **params, int nparams) {
	for(list_node_t *i = list_begin(&class->methods); i != list_end(&class->methods); i = list_next(i)) {
		ty_method_t *method = (ty_method_t *)i;
		if(strcmp(method->name, name) != 0 || method->nparams != nparams) {
			continue;
		}
		bool same = true;
		for(int p = 0; p < nparams && same; p++) {
			same = method->params[p] == params[p];
		}
		if(same) {
			return method;
		}
	}
	return NULL;
}

bool type_has_method(ty_t *class, const char *name) {
	for(list_node_t *i = list_begin(&class->methods); i != list_end(&class->methods); i = list_next(i)) {
		if(strcmp(((ty_method_t *)i)->name, name) == 0) {
			return true;
		}
	}
	return false;
}

/* a is at least as specific as b if every parameter of a converts to the one of b */
static bool more_specific(ty_method_t *a, ty_method_t *b) {
	for(int p = 0; p < a->nparams; p++) {
		if(!type_assignable(a->params[p], b->params[p])) {
			return false;
		}
	}
	return true;
}

/*
	overload resolution: among the methods whose parameters the arguments
	convert to, pick the one that is more specific than all others.
*/
ty_method_t *type_resolve_method(ty_t *class, const char *name, ty_t **args, int nargs, bool *ambiguous) {
	ty_method_t *best = NULL;

	*ambiguous = false;

	for(list_node_t *i = list_begin(&class->methods); i != list_end(&class->methods); i = list_next(i)) {
		ty_method_t *method = (ty_method_t *)i;

		if(strcmp(method->name, name) != 0 || method->nparams != nargs) {
			continue;
		}

		bool applicable = true;
		for(int a = 0; a < nargs && applicable; a++) {
			applicable = type_assignable(args[a], method->params[a]);
		}
		if(!applicable) {
			continue;
		}

		if(!best || (more_specific(method, best) && !more_specific(best, method))) {
			best       = method;
			*ambiguous = false;
		} else if(!more_specific(best, method)) {
			*ambiguous = true;
		}
	}

	/* the winner must beat every applicable candidate, not just the ones after it */
	if(best && !*ambiguous) {
		for(list_node_t *i = list_begin(&class->methods); i != list_end(&class->methods); i = list_next(i)) {
			ty_method_t *method = (ty_method_t *)i;
			if(method == best || strcmp(method->name, name) != 0 || method->nparams != nargs) {
				continue;
			}
			bool applicable = true;
			for(int a = 0; a < nargs && applicable; a++) {
				applicable = type_assignable(args[a], method->params[a]);
			}
			if(applicable && !more_specific(best, method)) {
				*ambiguous = true;
			}
		}
	}

	return *ambiguous ? NULL : best;
}
