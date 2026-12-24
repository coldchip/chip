#ifndef TYPE_H
#define TYPE_H

#include <stdbool.h>
#include "list.h"
#include "tokenize.h"

typedef enum {
	TY_VOID,
	TY_INT,     /* 64-bit signed integer */
	TY_CHAR,    /* 8-bit unsigned integer */
	TY_FLOAT,   /* 64-bit IEEE 754 */
	TY_NULL,    /* type of the null literal, converts to any reference type */
	TY_CLASS,
	TY_ARRAY
} ty_kind_t;

typedef struct ty_t {
	list_node_t           node;
	ty_kind_t             kind;
	char                 *name;
	struct ty_t          *element;    /* TY_ARRAY: element type */
	struct ty_t          *array_of;   /* cached T[] of this type */
	list_t                variables;  /* TY_CLASS: fields, in declaration order */
	list_t                methods;    /* TY_CLASS: methods, including overloads */
	int                   nfields;
	token_t              *token;      /* TY_CLASS: where it was declared */
} ty_t;

typedef struct ty_variable_t {
	list_node_t           node;
	ty_t                 *type;
	char                 *name;
	int                   offset;     /* field index */
} ty_variable_t;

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

ty_variable_t       *type_insert_variable(ty_t *class, const char *name, ty_t *type);
ty_variable_t       *type_get_variable(ty_t *class, const char *name);

ty_method_t         *type_insert_method(ty_t *class, const char *name, ty_t **params, int nparams, ty_t *type, token_t *token);
ty_method_t         *type_find_exact(ty_t *class, const char *name, ty_t **params, int nparams);
ty_method_t         *type_resolve_method(ty_t *class, const char *name, ty_t **args, int nargs, bool *ambiguous);
bool                 type_has_method(ty_t *class, const char *name);

char                *type_signature(const char *prefix, const char *name, ty_t **types, int count);

#endif
