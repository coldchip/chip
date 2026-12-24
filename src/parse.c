#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include "chip.h"
#include "tokenize.h"
#include "parse.h"

node_t *new_node(node_type_t type, token_t *token) {
	node_t *node  = malloc(sizeof(node_t));
	node->type  = type;
	node->token = token;
	node->data_type = NULL;
	node->left  = NULL;
	node->right = NULL;
	node->index = NULL;
	node->body  = NULL;
	node->alternate = NULL;
	node->init = NULL;
	node->condition = NULL;
	node->increment = NULL;
	node->args = NULL;
	node->array_depth = 0;

	node->ty = NULL;

	node->method = NULL;

	node->offset = 0;

	list_clear(&node->bodylist);

	return node;
}

node_t *new_node_binary(node_type_t type, token_t *token, node_t *left, node_t *right) {
	node_t *node = new_node(type, token);

	if(left) {
		node->left = left;
	}

	if(right) {
		node->right = right;
	}

	return node;
}

bool is_import(token_t **current) {
	if(equals_string(current, "import")) {
		return true;
	}
	return false;
}

bool is_class(token_t **current) {
	if(equals_string(current, "class")) {
		return true;
	}
	return false;
}

bool is_method(token_t **current) {
	if(equals_string(current, "method")) {
		return true;
	}
	return false;
}

/*
	<identifier>()
*/

bool is_call(token_t **current) {
	token_t *state = *current;

	if(consume_type(current, TK_IDENTIFIER)) {
		if(consume_string(current, "(")) {
			*current = state;
			return true;
		}
	}
	*current = state;
	return false;
}

/* 
	<type> a = (expr)
*/

bool is_declaration(token_t **current) {
	token_t *state = *current;

	if(consume_type(current, TK_IDENTIFIER)) {
		if(consume_string(current, "<")) {
			if(!consume_type(current, TK_IDENTIFIER)) {
				*current = state;
				return false;
			}
			if(!consume_string(current, ">")) {
				*current = state;
				return false;
			}
		}
		while(consume_string(current, "[")) {
			if(!consume_string(current, "]")) {
				*current = state;
				return false;
			}
		}
		if(consume_type(current, TK_IDENTIFIER)) {
			*current = state;
			return true;
		}
	}
	*current = state;
	return false;
}

/*
	type?[]?...[]
*/

node_t *parse_type(token_t **current) {
	node_t *node = new_node(ND_TYPE, *current);
	expect_type(current, TK_IDENTIFIER);
	if(consume_string(current, "<")) {
		/* class template <K, V, ...> */
		expect_type(current, TK_IDENTIFIER);
		expect_string(current, ">");
	}
	while(consume_string(current, "[")) {
		node->array_depth++;
		expect_string(current, "]");
	}

	return node;
}

static node_t *parse_program(token_t **current) {
	node_t *node = new_node(ND_PROGRAM, NULL);

	while((*current)->type != TK_EOF) {
		if(is_import(current)) {
			list_insert(list_end(&node->bodylist), parse_import(current));
		} else if(is_class(current)) {
			list_insert(list_end(&node->bodylist), parse_class(current));
		} else {
			printf("error: import or class expected\n");
			exit(1);
		}
	}

	return node;
}

static node_t *parse_import(token_t **current) {
	node_t *node = new_node(ND_IMPORT, NULL);

	expect_string(current, "import");
	char *module = (*current)->data;
	expect_type(current, TK_IDENTIFIER);
	expect_string(current, ";");

	char filename[1024];
	sprintf(filename, "libchip/%s.chip", module);

	char *input = read_file(filename);
	list_t tokens;
	list_clear(&tokens);
	tokenize(input, &tokens);
	node->body = parse(&tokens);

	return node;
}

static node_t *parse_class(token_t **current) {
	node_t *node = new_node(ND_CLASS, NULL);

	expect_string(current, "class");

	node->token = *current;

	expect_type(current, TK_IDENTIFIER);

	if(consume_string(current, "<")) {
		/* class template <K, V, ...> */
		expect_type(current, TK_IDENTIFIER);
		expect_string(current, ">");
	}

	expect_string(current, "{");

	while(!equals_string(current, "}")) {
		if(is_method(current)) {
			list_insert(list_end(&node->bodylist), parse_method(current));
		} else {
			list_insert(list_end(&node->bodylist), parse_class_declaration(current));
		}
	}

	expect_string(current, "}");

	return node;
}

/*
	method <identifier>(<args>) {
		
	}

	method operator<op>() {
		
	}
*/

static node_t *parse_method(token_t **current) {
	node_t *node = new_node(ND_METHOD, NULL);

	expect_string(current, "method");

	if(consume_string(current, "operator")) {
		node->token = *current;
		expect_type(current, TK_PUNCTUATION);
	} else {
		node->token = *current;
		expect_type(current, TK_IDENTIFIER);
	}

	expect_string(current, "(");
	node->args = parse_params(current);
	expect_string(current, ")");

	expect_string(current, ":");

	node->data_type = parse_type(current);

	expect_string(current, "{");

	while(!equals_string(current, "}")) {
		list_insert(list_end(&node->bodylist), parse_stmt(current));
	}

	expect_string(current, "}");

	return node;
}

node_t *parse_class_declaration(token_t **current) {
	node_t *type = parse_type(current);

	node_t *node = new_node(ND_CLASS_DECL, *current);
	node->data_type = type;
	expect_type(current, TK_IDENTIFIER);
	expect_string(current, ";");

	return node;
}

node_t *parse_param(token_t **current) {
	node_t *type = parse_type(current);

	node_t *node = new_node(ND_VARIABLE, *current);
	node->data_type = type;
	expect_type(current, TK_IDENTIFIER);

	return node;
}

node_t *parse_params(token_t **current) {
	node_t *node = new_node(ND_PARAM, NULL);
	if(equals_string(current, ")")) {
		return node;
	}

	list_insert(list_end(&node->bodylist), parse_param(current));

	while(!equals_string(current, ")")) {
		expect_string(current, ",");
		list_insert(list_end(&node->bodylist), parse_param(current));
	}
	return node;
}

node_t *parse_arg(token_t **current) {
	node_t *node = parse_expr(current);
	return node;
}

node_t *parse_args(token_t **current) {
	node_t *node = new_node(ND_ARG, NULL);
	if(equals_string(current, ")")) {
		return node;
	}

	list_insert(list_end(&node->bodylist), parse_arg(current));

	while(!equals_string(current, ")")) {
		expect_string(current, ",");
		list_insert(list_end(&node->bodylist), parse_arg(current));
	}
	return node;
}

static node_t *parse_declaration(token_t **current) {
	node_t *type = parse_type(current);

	node_t *node = new_node(ND_DECL, *current);
	node->data_type = type;

	expect_type(current, TK_IDENTIFIER);

	if(equals_string(current, "=")) {
		prev(current);
		node->body = parse_expr(current);
	}

	return node;
}

static node_t *parse_stmt(token_t **current) {
	if(consume_string(current, "if")) {
		node_t *node = new_node(ND_IF, *current);
		expect_string(current, "(");
		node->condition = parse_expr(current);
		expect_string(current, ")");
		node->body = parse_stmt(current);
		if(consume_string(current, "else")) {
			node->alternate = parse_stmt(current);
		}
		return node;
	} else if(consume_string(current, "while")) {
		node_t *node = new_node(ND_WHILE, *current);

		expect_string(current, "(");
		node->condition = parse_expr(current);
		expect_string(current, ")");
		node->body = parse_stmt(current);
		return node;
	} else if(consume_string(current, "for")) {
		node_t *node = new_node(ND_FOR, *current);

		expect_string(current, "(");

		node->init = parse_declaration(current);

		expect_string(current, ";");
		
		node->condition = parse_expr(current);

		expect_string(current, ";");

		node->increment = parse_expr(current);

		expect_string(current, ")");
		node->body = parse_stmt(current);
		return node;
	} else if(consume_string(current, "{")) {
		node_t *node = new_node(ND_BLOCK, *current);

		while(!equals_string(current, "}")) {
			list_insert(list_end(&node->bodylist), parse_stmt(current));
		}

		expect_string(current, "}");

		return node;
	} else if(consume_string(current, "return")) {
		node_t *node = new_node(ND_RETURN, *current);
		if(!equals_string(current, ";")) {
			node->body = parse_expr(current);
		}
		expect_string(current, ";");
		return node;
	} else if(is_declaration(current)) {
		node_t *node = parse_declaration(current);
		expect_string(current, ";");
		return node;
	} else {
		node_t *node = new_node(ND_EXPR, *current);
		node->body = parse_expr(current);
		expect_string(current, ";");

		return node;
	}
}

node_t *parse(list_t *tokens) {
	token_t *current = (token_t*)list_begin(tokens);
	return parse_program(&current);
}