#ifndef TYPE_H
#define TYPE_H

#include <stdbool.h>
#include <stdint.h>
#include "list.h"
#include "tokenize.h"

typedef enum {
	TY_VOID,
	TY_INT,     /* 64-bit signed integer */
	TY_CHAR,    /* 8-bit unsigned integer */
	TY_FLOAT,   /* 64-bit IEEE 754 */
	TY_NULL,    /* type of the null literal, converts to any reference type */
	TY_CLASS,
	TY_ARRAY,
	TY_PARAM    /* type parameter T of a generic class, a reference type */
} ty_kind_t;

/*
	Generics work by erasure: a generic class is checked and compiled once,
	with its type parameters as opaque reference types. List<Token> is an
	instance type that only exists for checking; its members are the
	class's members with T replaced by Token.
*/
typedef struct ty_t {
	list_node_t           node;       /* in the type list, or an instance in its class's instances */
	ty_kind_t             kind;
	char                 *name;
	struct ty_t          *element;    /* TY_ARRAY: element type */
	struct ty_t          *array_of;   /* cached T[] of this type */
	list_t                variables;  /* TY_CLASS: fields, in declaration order */
	list_t                statics;    /* TY_CLASS: static fields */
	list_t                methods;    /* TY_CLASS: methods, including overloads */
	list_t                constants;  /* TY_CLASS: constants */
	int                   nfields;    /* including the inherited fields, which come first */
	token_t              *token;      /* TY_CLASS: where it was declared */
	void                 *decl;       /* TY_CLASS: the ND_CLASS node */
	struct ty_t          *parent;     /* TY_CLASS: the class it extends, NULL for none */
	int                   id;         /* TY_CLASS: index in the class table, classes are numbered depth first */
	int                   last;       /* TY_CLASS: id of its last descendant, its own id if none */
	int                   vsize;      /* TY_CLASS: virtual slots, including the inherited ones */

	struct ty_t         **params;     /* generic class: its type parameters */
	int                   nparams;
	list_t                instances;  /* generic class: instance types made so far */
	struct ty_t          *generic;    /* instance: the generic class */
	struct ty_t         **args;       /* instance: the type arguments */
	struct ty_t          *owner;      /* TY_PARAM: the generic class */
	int                   index;      /* TY_PARAM: position in the parameter list */
} ty_t;

typedef struct ty_variable_t {
	list_node_t           node;
	ty_t                 *type;
	char                 *name;
	ty_t                 *owner;
	int                   offset;     /* field index, for static fields the index among all static fields */
} ty_variable_t;

typedef struct ty_constant_t {
	list_node_t           node;
	char                 *name;
	ty_t                 *type;       /* int, char or float */
	int64_t               value;
	double                fvalue;
	token_t              *token;
} ty_constant_t;

typedef struct ty_method_t {
	list_node_t           node;
	ty_t                 *owner;
	char                 *name;
	ty_t                 *type;       /* return type */
	ty_t                **params;
	int                   nparams;    /* not counting 'this' */
	char                 *signature;  /* e.g. String.append(char[],int) */
	token_t              *token;

	/* filled in by the semantic analyzer and the code generator */
	void                 *decl;       /* the ND_METHOD node */
	int                   nlocals;    /* local slots, including 'this' and parameters */
	int                   index;      /* position in the bytecode method table, -1 until used */
	int                   vslot;      /* virtual slot if a subclass overrides it, else -1 */
	struct ty_method_t   *super_call; /* constructor: the parent's constructor it runs first, unless it calls super(...) */
} ty_method_t;

void                 type_init(void);

ty_t                *type_get(const char *name);
ty_t                *type_insert_class(const char *name, token_t *token);
ty_t                *type_array_of(ty_t *element);
ty_t                *type_builtin(ty_kind_t kind);

bool                 type_is_numeric(ty_t *type);
bool                 type_is_integer(ty_t *type);
bool                 type_is_reference(ty_t *type);

ty_t                *type_common(ty_t *left, ty_t *right);
bool                 type_assignable(ty_t *from, ty_t *to);
int                  type_conversion_cost(ty_t *from, ty_t *to);

ty_t                *type_insert_param(ty_t *class, const char *name);
ty_t                *type_instantiate(ty_t *generic, ty_t **args);
ty_t                *type_base(ty_t *class);
ty_t                *type_subst(ty_t *class, ty_t *type);

ty_constant_t       *type_insert_constant(ty_t *class, const char *name, ty_t *type, int64_t value, double fvalue, token_t *token);
ty_constant_t       *type_get_constant(ty_t *class, const char *name);

ty_variable_t       *type_insert_variable(ty_t *class, const char *name, ty_t *type);
ty_variable_t       *type_get_variable(ty_t *class, const char *name);
ty_variable_t       *type_insert_static(ty_t *class, const char *name, ty_t *type, int index);
ty_variable_t       *type_get_static(ty_t *class, const char *name);
bool                 type_is_subclass(ty_t *class, ty_t *ancestor);

ty_method_t         *type_insert_method(ty_t *class, const char *name, ty_t **params, int nparams, ty_t *type, token_t *token);
ty_method_t         *type_find_exact(ty_t *class, const char *name, ty_t **params, int nparams);
ty_method_t         *type_resolve_method(ty_t *class, const char *name, ty_t **args, int nargs, bool *ambiguous);
bool                 type_has_method(ty_t *class, const char *name);
bool                 type_has_own_method(ty_t *class, const char *name);
ty_method_t         *type_next_candidate(ty_t *class, const char *name, ty_method_t *after);

char                *type_signature(const char *prefix, const char *name, ty_t **types, int count);

#endif
