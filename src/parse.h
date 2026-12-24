#ifndef PARSE_H
#define PARSE_H

#include <stdbool.h>
#include <stdint.h>
#include "tokenize.h"
#include "type.h"

typedef enum {
	/* declarations */
	ND_PROGRAM,
	ND_CLASS,
	ND_FIELD,
	ND_CONST,
	ND_METHOD,
	ND_TYPE,
	ND_PARAM,
	ND_ARG,
	/* statements */
	ND_BLOCK,
	ND_IF,
	ND_WHILE,
	ND_DO,
	ND_FOR,
	ND_SWITCH,
	ND_CASE,
	ND_BREAK,
	ND_CONTINUE,
	ND_RETURN,
	ND_DECL,
	ND_EXPR,
	/* expressions */
	ND_ASSIGN,
	ND_COMPOUND,
	ND_TERNARY,
	ND_OR,
	ND_AND,
	ND_BITOR,
	ND_BITXOR,
	ND_BITAND,
	ND_EQ,
	ND_NE,
	ND_LT,
	ND_LE,
	ND_GT,
	ND_GE,
	ND_SHL,
	ND_SHR,
	ND_ADD,
	ND_SUB,
	ND_MUL,
	ND_DIV,
	ND_MOD,
	ND_NEG,
	ND_NOT,
	ND_BITNOT,
	ND_CAST,
	ND_MEMBER,
	ND_INDEX,
	ND_CALL,
	ND_NEW,
	ND_NEWARRAY,
	ND_SYSCALL,
	ND_VARIABLE,
	ND_NUMBER,
	ND_FLOAT,
	ND_CHAR,
	ND_STRING,
	ND_NULL,
	ND_INSTANCEOF,
	ND_SUPER
} node_type_t;

typedef struct node_t {
	list_node_t      node;

	node_type_t      type;
	token_t         *token;

	struct node_t   *data_type;  /* ND_TYPE of declarations, casts, new, syscall, instanceof, method returns and the class a class extends */
	struct node_t   *left;
	struct node_t   *right;
	struct node_t   *args;       /* ND_PARAM of methods and class type parameters, ND_ARG of calls and case values */
	struct node_t   *init;       /* for loop init */
	struct node_t   *condition;
	struct node_t   *increment;  /* for loop increment */
	struct node_t   *index;
	struct node_t   *body;
	struct node_t   *alternate;

	list_t           bodylist;    /* statements, members, arguments; ND_TYPE: its type arguments */

	int              array_depth; /* ND_TYPE: number of [] */
	node_type_t      op;          /* ND_COMPOUND: the operator of +=, -=, ..., ++ and -- */
	bool             postfix;     /* ND_COMPOUND: x++ and x-- produce the old value */
	bool             is_static;   /* ND_FIELD: a static field; ND_MEMBER: an access to one */

	int64_t          value;       /* ND_NUMBER and ND_CHAR */
	double           fvalue;      /* ND_FLOAT */

	/* filled in by the semantic analyzer */
	ty_t            *ty;          /* type of an expression */
	ty_method_t     *method;      /* method being defined or called */
	int              offset;      /* local variable slot or field index */
	bool             is_class;    /* ND_VARIABLE that names a class, e.g. Console in Console.write() */
} node_t;

node_t            *new_node(node_type_t type, token_t *token);
node_t            *new_node_binary(node_type_t type, token_t *token, node_t *left, node_t *right);

node_t            *parse_type(token_t **current);
node_t            *parse_args(token_t **current);
node_t            *parse_program(const char *file);

/* parse_expr.c */
node_t            *parse_expr(token_t **current);

#endif
