#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include "chip.h"
#include "tokenize.h"
#include "parse.h"

/*
	Expression grammar, lowest precedence first:

	expr       = assign
	assign     = ternary (("=" | "+=" | "-=" | "*=" | "/=" | "%=" | "&=" | "|=" | "^=" | "<<=" | ">>=") assign)?
	ternary    = or ("?" expr ":" ternary)?
	or         = and ("||" and)*
	and        = bitor ("&&" bitor)*
	bitor      = bitxor ("|" bitxor)*
	bitxor     = bitand ("^" bitand)*
	bitand     = equality ("&" equality)*
	equality   = relational (("==" | "!=") relational)*
	relational = shift (("<" | "<=" | ">" | ">=") shift | "instanceof" type)*
	shift      = add (("<<" | ">>") add)*
	add        = mul (("+" | "-") mul)*
	mul        = unary (("*" | "/" | "%") unary)*
	unary      = ("-" | "!" | "~" | "++" | "--") unary | "<" type ">" unary | postfix
	postfix    = primary ("[" expr "]" | "." name | "." name "(" args ")" | "++" | "--")*
	primary    = "new" type "(" args ")" | "syscall" "(" number ("," expr)* ")" ":" type
	           | "(" expr ")" | name "(" args ")" | name | number | char | string | "null"
	           | "true" | "false" | "super" "(" args ")" | "super"

	The binary levels from 'or' to 'mul' are all left-associative, so they
	share one function driven by the table below.
*/

typedef struct binary_op_t {
	const char  *op;
	node_type_t  type;
} binary_op_t;

static const binary_op_t level_or[]         = { { "||", ND_OR }, { NULL, 0 } };
static const binary_op_t level_and[]        = { { "&&", ND_AND }, { NULL, 0 } };
static const binary_op_t level_bitor[]      = { { "|", ND_BITOR }, { NULL, 0 } };
static const binary_op_t level_bitxor[]     = { { "^", ND_BITXOR }, { NULL, 0 } };
static const binary_op_t level_bitand[]     = { { "&", ND_BITAND }, { NULL, 0 } };
static const binary_op_t level_equality[]   = { { "==", ND_EQ }, { "!=", ND_NE }, { NULL, 0 } };
static const binary_op_t level_relational[] = { { "<", ND_LT }, { "<=", ND_LE }, { ">", ND_GT }, { ">=", ND_GE }, { NULL, 0 } };
static const binary_op_t level_shift[]      = { { "<<", ND_SHL }, { ">>", ND_SHR }, { NULL, 0 } };
static const binary_op_t level_add[]        = { { "+", ND_ADD }, { "-", ND_SUB }, { NULL, 0 } };
static const binary_op_t level_mul[]        = { { "*", ND_MUL }, { "/", ND_DIV }, { "%", ND_MOD }, { NULL, 0 } };

static const binary_op_t *binary_levels[] = {
	level_or, level_and, level_bitor, level_bitxor, level_bitand,
	level_equality, level_relational, level_shift, level_add, level_mul,
};

#define BINARY_LEVELS ((int)(sizeof(binary_levels) / sizeof(binary_levels[0])))

static const binary_op_t compound_ops[] = {
	{ "+=",  ND_ADD }, { "-=",  ND_SUB }, { "*=", ND_MUL   }, { "/=", ND_DIV    },
	{ "%=",  ND_MOD }, { "&=",  ND_BITAND }, { "|=", ND_BITOR }, { "^=", ND_BITXOR },
	{ "<<=", ND_SHL }, { ">>=", ND_SHR }, { NULL, 0 },
};

static node_t *parse_assign(token_t **current);
static node_t *parse_ternary(token_t **current);
static node_t *parse_binary(token_t **current, int level);
static node_t *parse_unary(token_t **current);
static node_t *parse_postfix(token_t **current);
static node_t *parse_primary(token_t **current);

node_t *parse_expr(token_t **current) {
	return parse_assign(current);
}

static node_t *new_compound(token_t *token, node_type_t op, node_t *target, node_t *value, bool postfix) {
	node_t *node = new_node_binary(ND_COMPOUND, token, target, value);
	node->op      = op;
	node->postfix = postfix;
	return node;
}

/* the 1 in ++x and x++ */
static node_t *new_one(token_t *token) {
	node_t *one = new_node(ND_NUMBER, token);
	one->value = 1;
	return one;
}

static node_t *parse_assign(token_t **current) {
	node_t  *node  = parse_ternary(current);
	token_t *token = *current;

	if(consume_string(current, "=")) {
		return new_node_binary(ND_ASSIGN, token, node, parse_assign(current));
	}

	for(const binary_op_t *op = compound_ops; op->op; op++) {
		if(consume_string(current, op->op)) {
			return new_compound(token, op->type, node, parse_assign(current), false);
		}
	}

	return node;
}

static node_t *parse_ternary(token_t **current) {
	node_t  *node  = parse_binary(current, 0);
	token_t *token = *current;

	if(consume_string(current, "?")) {
		node_t *ternary = new_node(ND_TERNARY, token);
		ternary->condition = node;
		ternary->left      = parse_expr(current);
		expect_string(current, ":");
		ternary->right     = parse_ternary(current);
		return ternary;
	}

	return node;
}

static node_t *parse_binary(token_t **current, int level) {
	if(level == BINARY_LEVELS) {
		return parse_unary(current);
	}

	node_t *node = parse_binary(current, level + 1);

	for(;;) {
		token_t           *token = *current;
		const binary_op_t *op    = binary_levels[level];

		if(op == level_relational && consume_string(current, "instanceof")) {
			node_t *test = new_node(ND_INSTANCEOF, token);
			test->left      = node;
			test->data_type = parse_type(current);
			node = test;
			continue;
		}

		while(op->op && !consume_string(current, op->op)) {
			op++;
		}
		if(!op->op) {
			return node;
		}

		node = new_node_binary(op->type, token, node, parse_binary(current, level + 1));
	}
}

static node_t *parse_unary(token_t **current) {
	token_t *token = *current;

	if(consume_string(current, "-")) {
		node_t *body = parse_unary(current);
		/* fold negative literals so -1 is a single push */
		if(body->type == ND_NUMBER) {
			body->value = (int64_t)(0 - (uint64_t)body->value);
			return body;
		}
		if(body->type == ND_FLOAT) {
			body->fvalue = -body->fvalue;
			return body;
		}
		node_t *node = new_node(ND_NEG, token);
		node->body = body;
		return node;
	}
	if(consume_string(current, "!")) {
		node_t *node = new_node(ND_NOT, token);
		node->body = parse_unary(current);
		return node;
	}
	if(consume_string(current, "~")) {
		node_t *node = new_node(ND_BITNOT, token);
		node->body = parse_unary(current);
		return node;
	}
	if(consume_string(current, "++")) {
		return new_compound(token, ND_ADD, parse_unary(current), new_one(token), false);
	}
	if(consume_string(current, "--")) {
		return new_compound(token, ND_SUB, parse_unary(current), new_one(token), false);
	}
	if(consume_string(current, "<")) {
		node_t *node = new_node(ND_CAST, token);
		node->data_type = parse_type(current);
		expect_string(current, ">");
		node->body = parse_unary(current);
		return node;
	}
	return parse_postfix(current);
}

static node_t *parse_postfix(token_t **current) {
	node_t *node = parse_primary(current);

	for(;;) {
		token_t *token = *current;

		if(consume_string(current, "[")) {
			node_t *index = new_node(ND_INDEX, token);
			index->body  = node;
			index->index = parse_expr(current);
			expect_string(current, "]");
			node = index;
			continue;
		}

		if(consume_string(current, ".")) {
			token_t *name = expect_identifier(current);
			node_t  *member;
			if(consume_string(current, "(")) {
				member = new_node(ND_CALL, name);
				member->args = parse_args(current);
				expect_string(current, ")");
			} else {
				member = new_node(ND_MEMBER, name);
			}
			member->body = node;
			node = member;
			continue;
		}

		if(consume_string(current, "++")) {
			node = new_compound(token, ND_ADD, node, new_one(token), true);
			continue;
		}
		if(consume_string(current, "--")) {
			node = new_compound(token, ND_SUB, node, new_one(token), true);
			continue;
		}

		return node;
	}
}

static node_t *parse_number(token_t *token) {
	const char *text = token->data;

	if(strchr(text, '.')) {
		node_t *node = new_node(ND_FLOAT, token);
		node->fvalue = strtod(text, NULL);
		return node;
	}

	int base = 10;
	if(text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
		base = 16;
		text += 2;
	} else if(text[0] == '0' && (text[1] == 'b' || text[1] == 'B')) {
		base = 2;
		text += 2;
	}

	errno = 0;
	unsigned long long value = strtoull(text, NULL, base);
	if(errno == ERANGE) {
		error_at(token, "number %s does not fit in 64 bits", token->data);
	}

	node_t *node = new_node(ND_NUMBER, token);
	node->value = (int64_t)value;
	return node;
}

static node_t *parse_primary(token_t **current) {
	token_t *token = *current;

	if(consume_string(current, "new")) {
		node_t *type = parse_type(current);
		node_t *node;

		expect_string(current, "(");
		if(type->array_depth > 0) {
			/* new int[](length) */
			node = new_node(ND_NEWARRAY, token);
			node->args = parse_expr(current);
		} else {
			/* new Class(args) */
			node = new_node(ND_NEW, token);
			node->args = parse_args(current);
		}
		expect_string(current, ")");

		node->data_type = type;
		return node;
	}

	if(consume_string(current, "syscall")) {
		node_t *node = new_node(ND_SYSCALL, token);

		expect_string(current, "(");
		token_t *number = *current;
		if(!consume_type(current, TK_NUMBER) || strchr(number->data, '.')) {
			error_at(number, "syscall needs a syscall number first");
		}
		node->value = parse_number(number)->value;

		node->args = new_node(ND_ARG, token);
		while(consume_string(current, ",")) {
			list_insert(list_end(&node->args->bodylist), parse_expr(current));
		}
		expect_string(current, ")");

		expect_string(current, ":");
		node->data_type = parse_type(current);
		return node;
	}

	if(consume_string(current, "(")) {
		node_t *node = parse_expr(current);
		expect_string(current, ")");
		return node;
	}

	if(consume_string(current, "null")) {
		return new_node(ND_NULL, token);
	}

	/* true and false are the integers 1 and 0 */
	if(consume_string(current, "true") || consume_string(current, "false")) {
		node_t *node = new_node(ND_NUMBER, token);
		node->value = token->data[0] == 't';
		return node;
	}

	/* super.name(args) calls the parent's method, super(args) its constructor */
	if(consume_string(current, "super")) {
		node_t *node = new_node(ND_SUPER, token);
		if(consume_string(current, "(")) {
			node_t *call = new_node(ND_CALL, token);
			call->body = node;
			call->args = parse_args(current);
			expect_string(current, ")");
			return call;
		}
		return node;
	}

	if(equals_type(current, TK_IDENTIFIER) && !is_keyword(token->data)) {
		next(current);
		if(consume_string(current, "(")) {
			/* foo(args) calls this.foo(args) */
			node_t *call = new_node(ND_CALL, token);
			call->args = parse_args(current);
			expect_string(current, ")");
			return call;
		}
		return new_node(ND_VARIABLE, token);
	}

	if(consume_type(current, TK_NUMBER)) {
		return parse_number(token);
	}

	if(consume_type(current, TK_CHAR)) {
		node_t *node = new_node(ND_CHAR, token);
		node->value = (unsigned char)token->data[0];
		return node;
	}

	if(consume_type(current, TK_STRING)) {
		return new_node(ND_STRING, token);
	}

	if(token->type == TK_EOF) {
		error_at(token, "expected an expression but reached the end of the file");
	}
	error_at(token, "expected an expression but found '%s'", token->type == TK_STRING ? "string" : token->data);
}
