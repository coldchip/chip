#ifndef PARSE_H
#define PARSE_H

#include <stdbool.h>
#include "tokenize.h"
#include "varscope.h"
#include "type.h"

typedef enum {
	MOD_STATIC = (1 << 0),
	MOD_PROTECTED = (1 << 1)
} modifier_t;

typedef enum {
	ND_IMPORT,
	ND_PROGRAM,
	ND_CLASS,
	ND_TYPE,
	ND_PARAM,
	ND_ARG,
	ND_METHOD,
	ND_MEMBER,
	ND_NEWARRAY,
	ND_ARRAYMEMBER,
	ND_NEW,
	ND_BLOCK,
	ND_IF,
	ND_WHILE,
	ND_FOR,
	ND_VARIABLE,
	ND_EXPR,
	ND_CLASS_DECL,
	ND_DECL,
	ND_ASSIGN,
	ND_EQ,
	ND_GT,
	ND_LT,
	ND_ADD,
	ND_SUB,
	ND_MUL,
	ND_DIV,
	ND_MOD,
	ND_NEG,
	ND_OR,
	ND_AND,
	ND_BITNOT,
	ND_BITOR,
	ND_BITXOR,
	ND_BITAND,
	ND_SHR,
	ND_SHL,
	ND_NOT,
	ND_CAST,
	ND_NUMBER,
	ND_FLOAT,
	ND_CHAR,
	ND_STRING,
	ND_RETURN,
	ND_CALL,
	ND_SYSCALL,
} node_type_t;

typedef struct node_t {
	list_node_t node;

	node_type_t type;
	struct node_t *data_type;
	struct node_t *left;
	struct node_t *right;
	struct node_t *args;
	struct node_t *init; // for loop init
	struct node_t *condition;
	struct node_t *increment; // for loop increment
	struct node_t *index;
	struct node_t *body;
	struct node_t *alternate;

	int array_depth;

	list_t bodylist;

	modifier_t modifier;

	ty_t *ty;

	token_t *token;

	ty_method_t *method;

	int offset;
} node_t;

node_t              *new_node(node_type_t type, token_t *token);
node_t              *new_node_binary(node_type_t type, token_t *token, node_t *left, node_t *right);

bool               is_import(token_t **current);
bool               is_class(token_t **current);
bool               is_method(token_t **current);
bool               is_call(token_t **current);
bool               is_declaration(token_t **current);

node_t              *parse_type(token_t **current);
static node_t       *parse_program(token_t **current);
static node_t       *parse_import(token_t **current);
static node_t       *parse_class(token_t **current);
static node_t       *parse_method(token_t **current);
node_t              *parse_class_declaration(token_t **current);
node_t              *parse_param(token_t **current);
node_t              *parse_params(token_t **current);
node_t              *parse_arg(token_t **current);
node_t              *parse_args(token_t **current);
static node_t       *parse_declaration(token_t **current);
static node_t       *parse_stmt(token_t **current);

node_t              *parse(list_t *tokens);

/*
	parse_expr.c
*/

node_t              *parse_expr(token_t **current);
static node_t       *parse_assign(token_t **current);
static node_t       *parse_or(token_t **current);
static node_t       *parse_and(token_t **current);
static node_t       *parse_bitor(token_t **current);
static node_t       *parse_bitxor(token_t **current);
static node_t       *parse_bitand(token_t **current);
static node_t       *parse_equality(token_t **current);
static node_t       *parse_relational(token_t **current);
static node_t       *parse_shift(token_t **current);
static node_t       *parse_add_sub(token_t **current);
static node_t       *parse_mul_div(token_t **current);
static node_t       *parse_unary(token_t **current);
static node_t       *parse_postfix(token_t **current);
node_t              *parse_primary(token_t **current);

#endif