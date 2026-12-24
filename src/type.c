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
	list_clear(&type->statics);
	list_clear(&type->methods);
	list_clear(&type->constants);
	list_clear(&type->instances);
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
	return type->kind == TY_CLASS || type->kind == TY_ARRAY || type->kind == TY_NULL || type->kind == TY_PARAM;
}

/*
	generics
*/

ty_t *type_insert_param(ty_t *class, const char *name) {
	ty_t *param = new_type(TY_PARAM, name);
	param->owner = class;
	param->index = class->nparams;

	class->params = xrealloc(class->params, sizeof(ty_t *) * (class->nparams + 1));
	class->params[class->nparams++] = param;
	return param;
}

/* List<Token>; instances are made once, so equal instances are the same ty_t */
ty_t *type_instantiate(ty_t *generic, ty_t **args) {
	bool own_params = true;
	for(int i = 0; i < generic->nparams; i++) {
		own_params = own_params && args[i] == generic->params[i];
	}
	/* inside class List<T>, List<T> is the class itself */
	if(own_params) {
		return generic;
	}

	for(list_node_t *i = list_begin(&generic->instances); i != list_end(&generic->instances); i = list_next(i)) {
		ty_t *instance = (ty_t *)i;
		bool  same     = true;
		for(int a = 0; a < generic->nparams && same; a++) {
			same = instance->args[a] == args[a];
		}
		if(same) {
			return instance;
		}
	}

	size_t length = strlen(generic->name) + 3;
	for(int a = 0; a < generic->nparams; a++) {
		length += strlen(args[a]->name) + 1;
	}
	char *name = xmalloc(length);
	char *p    = name + sprintf(name, "%s<", generic->name);
	for(int a = 0; a < generic->nparams; a++) {
		p += sprintf(p, a ? ",%s" : "%s", args[a]->name);
	}
	strcpy(p, ">");

	ty_t *instance = new_type(TY_CLASS, name);
	instance->generic = generic;
	instance->args    = xmalloc(sizeof(ty_t *) * generic->nparams);
	instance->token   = generic->token;
	memcpy(instance->args, args, sizeof(ty_t *) * generic->nparams);
	free(name);

	list_insert(list_end(&generic->instances), instance);
	return instance;
}

/* the class whose members an instance type uses */
ty_t *type_base(ty_t *class) {
	return class->generic ? class->generic : class;
}

/* a member's declared type as seen through 'class': for List<Token>, T becomes Token */
ty_t *type_subst(ty_t *class, ty_t *type) {
	if(!class->generic) {
		return type;
	}

	switch(type->kind) {
		case TY_PARAM:
			return type->owner == class->generic ? class->args[type->index] : type;
		case TY_ARRAY:
			return type_array_of(type_subst(class, type->element));
		case TY_CLASS: {
			/* a generic class stands for itself instantiated with its own parameters */
			ty_t  *generic = type_base(type);
			ty_t **from    = type->generic ? type->args : type->params;
			if(generic->nparams == 0) {
				return type;
			}
			ty_t **args = xmalloc(sizeof(ty_t *) * generic->nparams);
			for(int a = 0; a < generic->nparams; a++) {
				args[a] = type_subst(class, from[a]);
			}
			ty_t *instance = type_instantiate(generic, args);
			free(args);
			return instance;
		}
		default:
			return type;
	}
}

/*
	constants
*/

ty_constant_t *type_insert_constant(ty_t *class, const char *name, ty_t *type, int64_t value, double fvalue, token_t *token) {
	ty_constant_t *constant = xcalloc(1, sizeof(ty_constant_t));
	constant->name   = xstrdup(name);
	constant->type   = type;
	constant->value  = value;
	constant->fvalue = fvalue;
	constant->token  = token;

	list_insert(list_end(&class->constants), constant);
	return constant;
}

/* constants, fields and static fields are inherited */
ty_constant_t *type_get_constant(ty_t *class, const char *name) {
	for(class = type_base(class); class; class = class->parent) {
		for(list_node_t *i = list_begin(&class->constants); i != list_end(&class->constants); i = list_next(i)) {
			ty_constant_t *constant = (ty_constant_t *)i;
			if(strcmp(constant->name, name) == 0) {
				return constant;
			}
		}
	}
	return NULL;
}

/* whether 'class' is 'ancestor' or extends it, directly or not */
bool type_is_subclass(ty_t *class, ty_t *ancestor) {
	for(; class; class = class->parent) {
		if(class == ancestor) {
			return true;
		}
	}
	return false;
}

/* number of steps from a class up to one of its ancestors */
static int class_distance(ty_t *class, ty_t *ancestor) {
	int distance = 0;
	for(; class != ancestor; class = class->parent) {
		distance++;
	}
	return distance;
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
	Numbers promote to the wider type, references meet their own type or
	null, and classes their nearest common ancestor.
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
		if(left->kind == TY_CLASS && right->kind == TY_CLASS) {
			for(ty_t *ancestor = left; ancestor; ancestor = ancestor->parent) {
				if(type_is_subclass(right, ancestor)) {
					return ancestor;
				}
			}
		}
	}
	return NULL;
}

/*
	implicit conversions: char -> int -> float widening, null to any
	reference type and a class to a class it extends. Narrowing needs an
	explicit cast.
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
	if(from->kind == TY_CLASS && to->kind == TY_CLASS && type_is_subclass(from, to)) {
		return class_distance(from, to);
	}
	return -1;
}

ty_variable_t *type_insert_variable(ty_t *class, const char *name, ty_t *type) {
	ty_variable_t *variable = xcalloc(1, sizeof(ty_variable_t));
	variable->type   = type;
	variable->name   = xstrdup(name);
	variable->owner  = class;
	variable->offset = class->nfields++;

	list_insert(list_end(&class->variables), variable);
	return variable;
}

static ty_variable_t *find_variable(list_t *list, const char *name) {
	for(list_node_t *i = list_begin(list); i != list_end(list); i = list_next(i)) {
		ty_variable_t *variable = (ty_variable_t *)i;
		if(strcmp(variable->name, name) == 0) {
			return variable;
		}
	}
	return NULL;
}

ty_variable_t *type_get_variable(ty_t *class, const char *name) {
	for(class = type_base(class); class; class = class->parent) {
		ty_variable_t *variable = find_variable(&class->variables, name);
		if(variable) {
			return variable;
		}
	}
	return NULL;
}

ty_variable_t *type_insert_static(ty_t *class, const char *name, ty_t *type, int index) {
	ty_variable_t *variable = xcalloc(1, sizeof(ty_variable_t));
	variable->type   = type;
	variable->name   = xstrdup(name);
	variable->owner  = class;
	variable->offset = index;

	list_insert(list_end(&class->statics), variable);
	return variable;
}

ty_variable_t *type_get_static(ty_t *class, const char *name) {
	for(class = type_base(class); class; class = class->parent) {
		ty_variable_t *variable = find_variable(&class->statics, name);
		if(variable) {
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
	method->vslot     = -1;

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

bool type_has_own_method(ty_t *class, const char *name) {
	class = type_base(class);
	for(list_node_t *i = list_begin(&class->methods); i != list_end(&class->methods); i = list_next(i)) {
		if(strcmp(((ty_method_t *)i)->name, name) == 0) {
			return true;
		}
	}
	return false;
}

/* methods are inherited, constructors are not */
static bool is_constructor(const char *name) {
	return strcmp(name, "constructor") == 0;
}

bool type_has_method(ty_t *class, const char *name) {
	if(is_constructor(name)) {
		return type_has_own_method(class, name);
	}
	for(ty_t *c = type_base(class); c; c = c->parent) {
		if(type_has_own_method(c, name)) {
			return true;
		}
	}
	return false;
}

/* whether a class between 'class' and the method's owner declares the same method, overriding it */
static bool is_overridden_from(ty_t *class, ty_method_t *method) {
	for(ty_t *c = type_base(class); c != method->owner; c = c->parent) {
		if(type_find_exact(c, method->name, method->params, method->nparams)) {
			return true;
		}
	}
	return false;
}

/*
	the candidates for a call to 'name' on 'class', one after the other:
	the class's methods, then the inherited ones it does not override
*/
ty_method_t *type_next_candidate(ty_t *class, const char *name, ty_method_t *after) {
	ty_t        *owner = after ? after->owner : type_base(class);
	list_node_t *i     = after ? list_next(&after->node) : list_begin(&owner->methods);

	for(;;) {
		for(; i != list_end(&owner->methods); i = list_next(i)) {
			ty_method_t *method = (ty_method_t *)i;
			if(strcmp(method->name, name) == 0 && !is_overridden_from(class, method)) {
				return method;
			}
		}
		owner = owner->parent;
		if(!owner || is_constructor(name)) {
			return NULL;
		}
		i = list_begin(&owner->methods);
	}
}

/* a is at least as specific as b if every parameter of a converts to the one of b */
static bool more_specific(ty_t *class, ty_method_t *a, ty_method_t *b) {
	for(int p = 0; p < a->nparams; p++) {
		if(!type_assignable(type_subst(class, a->params[p]), type_subst(class, b->params[p]))) {
			return false;
		}
	}
	return true;
}

static bool applicable(ty_t *class, ty_method_t *method, const char *name, ty_t **args, int nargs) {
	if(strcmp(method->name, name) != 0 || method->nparams != nargs) {
		return false;
	}
	for(int a = 0; a < nargs; a++) {
		if(!type_assignable(args[a], type_subst(class, method->params[a]))) {
			return false;
		}
	}
	return true;
}

/*
	overload resolution: among the methods whose parameters the arguments
	convert to, pick the one that is more specific than all others.
	'class' can be an instance type, parameter types are seen through it.
*/
ty_method_t *type_resolve_method(ty_t *class, const char *name, ty_t **args, int nargs, bool *ambiguous) {
	ty_method_t *best = NULL;

	*ambiguous = false;

	for(ty_method_t *method = type_next_candidate(class, name, NULL); method; method = type_next_candidate(class, name, method)) {
		if(!applicable(class, method, name, args, nargs)) {
			continue;
		}

		if(!best || (more_specific(class, method, best) && !more_specific(class, best, method))) {
			best       = method;
			*ambiguous = false;
		} else if(!more_specific(class, best, method)) {
			*ambiguous = true;
		}
	}

	/* the winner must beat every applicable candidate, not just the ones after it */
	if(best && !*ambiguous) {
		for(ty_method_t *method = type_next_candidate(class, name, NULL); method; method = type_next_candidate(class, name, method)) {
			if(method != best && applicable(class, method, name, args, nargs) && !more_specific(class, best, method)) {
				*ambiguous = true;
			}
		}
	}

	return *ambiguous ? NULL : best;
}
