#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tokenize.h"
#include "parse.h"
#include "varscope.h"
#include "type.h"

node_t *parse_expr(token_t **current) {
	node_t *node = parse_assign(current);
	return node;
}

static node_t *parse_assign(token_t **current) {
	node_t *node = parse_or(current);
	if(consume_string(current, "=")) {
		return new_node_binary(ND_ASSIGN, *current, node, parse_assign(current));
	}
	return node;
}

static node_t *parse_or(token_t **current) {
	node_t *node = parse_and(current);
	for(;;) {
		if(consume_string(current, "||")) {
			node = new_node_binary(ND_OR, *current, node, parse_and(current));
			continue;
		}
		return node;
	}
}

static node_t *parse_and(token_t **current) {
	node_t *node = parse_bitor(current);
	for(;;) {
		if(consume_string(current, "&&")) {
			node = new_node_binary(ND_AND, *current, node, parse_bitor(current));
			continue;
		}
		return node;
	}
}

static node_t *parse_bitor(token_t **current) {
	node_t *node = parse_bitxor(current);
	for(;;) {
		if(consume_string(current, "|")) {
			node = new_node_binary(ND_BITOR, *current, node, parse_bitor(current));
			continue;
		}
		return node;
	}
}

static node_t *parse_bitxor(token_t **current) {
	node_t *node = parse_bitand(current);
	for(;;) {
		if(consume_string(current, "^")) {
			node = new_node_binary(ND_BITXOR, *current, node, parse_bitor(current));
			continue;
		}
		return node;
	}
}

static node_t *parse_bitand(token_t **current) {
	node_t *node = parse_equality(current);
	for(;;) {
		if(consume_string(current, "&")) {
			node = new_node_binary(ND_BITAND, *current, node, parse_bitor(current));
			continue;
		}
		return node;
	}
}

static node_t *parse_equality(token_t **current) {
	node_t *node = parse_relational(current);
	for(;;) {
		if(consume_string(current, "==")) {
			node = new_node_binary(ND_EQ, *current, node, parse_relational(current));
			continue;
		}
		return node;
	}
}

static node_t *parse_relational(token_t **current) {
	node_t *node = parse_shift(current);
	for(;;) {
		if(consume_string(current, ">")) {
			node = new_node_binary(ND_GT, *current, node, parse_shift(current));
			continue;
		}
		if(consume_string(current, "<")) {
			node = new_node_binary(ND_LT, *current, node, parse_shift(current));
			continue;
		}
		return node;
	}
}

static node_t *parse_shift(token_t **current) {
	node_t *node = parse_add_sub(current);
	for(;;) {
		if(consume_string(current, ">>")) {
			node = new_node_binary(ND_SHR, *current, node, parse_add_sub(current));
			continue;
		}
		if(consume_string(current, "<<")) {
			node = new_node_binary(ND_SHL, *current, node, parse_add_sub(current));
			continue;
		}
		return node;
	}
}

static node_t *parse_add_sub(token_t **current) {
	node_t *node = parse_mul_div(current);
	for(;;) {
		if(consume_string(current, "+")) {
			node = new_node_binary(ND_ADD, *current, node, parse_mul_div(current));
			continue;
		}
		if(consume_string(current, "-")) {
			node = new_node_binary(ND_SUB, *current, node, parse_mul_div(current));
			continue;
		}
		return node;
	}
}

static node_t *parse_mul_div(token_t **current) {
	node_t *node = parse_unary(current);
	for(;;) {
		if(consume_string(current, "*")) {
			node = new_node_binary(ND_MUL, *current, node, parse_unary(current));
			continue;
		}
		if(consume_string(current, "/")) {
			node = new_node_binary(ND_DIV, *current, node, parse_unary(current));
			continue;
		}
		if(consume_string(current, "%")) {
			node = new_node_binary(ND_MOD, *current, node, parse_unary(current));
			continue;
		}
		return node;
	}
}

static node_t *parse_unary(token_t **current) {
	if(consume_string(current, "-")) {
		node_t *node = new_node(ND_NEG, *current);
		node->body = parse_postfix(current);
		return node;
	}
	if(consume_string(current, "!")) {
		node_t *node = new_node(ND_NOT, *current);
		node->body = parse_postfix(current);
		return node;
	}
	if(consume_string(current, "~")) {
		node_t *node = new_node(ND_BITNOT, *current);
		node->body = parse_postfix(current);
		return node;
	}
	if(consume_string(current, "<")) {
		node_t *node = new_node(ND_CAST, *current);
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
			node_t *left = new_node(ND_ARRAYMEMBER, token);
			left->index = parse_expr(current);
			left->body = node;
			node = left;

			expect_string(current, "]");

			continue;
		}

		if(consume_string(current, ".")) {
			if(is_call(current)) {
				node_t *left = new_node(ND_CALL, *current);
				expect_type(current, TK_IDENTIFIER);
				expect_string(current, "(");
				left->args = parse_args(current);
				expect_string(current, ")");

				left->body = node;
				node = left;

			} else {
				node_t *left = new_node(ND_MEMBER, *current);
				left->body = node;
				node = left;
				expect_type(current, TK_IDENTIFIER);
			}

			continue;
		}
		return node;
	}
}

node_t *parse_primary(token_t **current) {
	token_t *token = *current;
	if(consume_string(current, "new")) {
		token_t *name = *current;

		node_t *type = parse_type(current);

		if(type->array_depth > 0) {
			node_t *node = new_node(ND_NEWARRAY, name);
			node->data_type = type;
			
			expect_string(current, "(");
			node->args = parse_expr(current);
			expect_string(current, ")");

			node->array_depth++;

			return node;
		} else {
			node_t *node = new_node(ND_NEW, name);
			node->data_type = type;
			expect_string(current, "(");
			node->args = parse_args(current);
			expect_string(current, ")");
			return node;
		}
	} else if(consume_string(current, "syscall")) {
		node_t *node = new_node(ND_SYSCALL, *current);
		expect_string(current, "(");
		node->args = parse_args(current);
		expect_string(current, ")");
		expect_string(current, ":");
		node->data_type = parse_type(current);
		return node;
	} else if(consume_string(current, "(")) {
		node_t *node = parse_expr(current);
		expect_string(current, ")");
		return node;
	} else if(consume_type(current, TK_IDENTIFIER)) {
		return new_node(ND_VARIABLE, token);
	} else if(consume_type(current, TK_NUMBER)) {
		if(strstr(token->data, ".") != NULL) {
			return new_node(ND_FLOAT, token);;
		} else {
			return new_node(ND_NUMBER, token);
		}
	} else if(consume_type(current, TK_CHAR)) {
		return new_node(ND_CHAR, token);
	} else if(consume_type(current, TK_STRING)) {
		return new_node(ND_STRING, token);
	} else {
		printf("error, unexpected token '%s', expecting expression\n", (*current)->data);
		exit(1);
	}
}