#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include <limits.h>
#include <unistd.h>
#include "chip.h"
#include "tokenize.h"
#include "parse.h"

/*
	Chip parser: a recursive descent parser that builds the syntax tree.
	Imported modules are parsed into the same ND_PROGRAM node.
*/

node_t *new_node(node_type_t type, token_t *token) {
	node_t *node = xcalloc(1, sizeof(node_t));
	node->type  = type;
	node->token = token;
	list_clear(&node->bodylist);
	return node;
}

node_t *new_node_binary(node_type_t type, token_t *token, node_t *left, node_t *right) {
	node_t *node = new_node(type, token);
	node->left  = left;
	node->right = right;
	return node;
}

/*
	<type> <name>: a name, optional type arguments, then [] pairs, then a
	name. Only looks ahead, the tokens are not consumed. In List<List<T>> x
	the lexer makes one >> token, which closes two levels.
*/

static bool is_declaration(token_t **current) {
	token_t *state  = *current;
	bool     result = false;

	if(equals_type(current, TK_IDENTIFIER) && !is_keyword((*current)->data)) {
		next(current);

		if(consume_string(current, "<")) {
			int depth = 1;
			while(depth > 0) {
				if(equals_type(current, TK_IDENTIFIER) && !is_keyword((*current)->data)) {
					next(current);
				} else if(consume_string(current, ",") || (consume_string(current, "[") && consume_string(current, "]"))) {
				} else if(consume_string(current, "<")) {
					depth++;
				} else if(consume_string(current, ">")) {
					depth--;
				} else if(consume_string(current, ">>")) {
					depth -= 2;
				} else {
					break;
				}
			}
			if(depth != 0) {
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
		result = equals_type(current, TK_IDENTIFIER) && !is_keyword((*current)->data);
	}

	*current = state;
	return result;
}

/* the > that closes type arguments; >> is split so its second half closes the outer list */
static void expect_closing_angle(token_t **current) {
	if(equals_string(current, ">>")) {
		(*current)->data[1] = '\0';
		(*current)->length  = 1;
		return;
	}
	expect_string(current, ">");
}

/*
	name<type, ...>[]...[]
*/

node_t *parse_type(token_t **current) {
	node_t *node = new_node(ND_TYPE, *current);
	expect_identifier(current);
	if(consume_string(current, "<")) {
		do {
			list_insert(list_end(&node->bodylist), parse_type(current));
		} while(consume_string(current, ","));
		expect_closing_angle(current);
	}
	while(consume_string(current, "[")) {
		node->array_depth++;
		expect_string(current, "]");
	}
	return node;
}

static node_t *parse_stmt(token_t **current);

static node_t *parse_block(token_t **current) {
	node_t *node = new_node(ND_BLOCK, *current);
	expect_string(current, "{");
	while(!equals_string(current, "}")) {
		if(equals_type(current, TK_EOF)) {
			error_at(node->token, "unterminated block");
		}
		list_insert(list_end(&node->bodylist), parse_stmt(current));
	}
	expect_string(current, "}");
	return node;
}

/*
	[static] <type> <name>;
*/

static node_t *parse_field(token_t **current) {
	bool    is_static = consume_string(current, "static");
	node_t *type      = parse_type(current);
	node_t *node      = new_node(ND_FIELD, expect_identifier(current));
	node->data_type = type;
	node->is_static = is_static;
	expect_string(current, ";");
	return node;
}

/*
	const <type> <name> = <literal>;
*/

static node_t *parse_const(token_t **current) {
	expect_string(current, "const");
	node_t *type = parse_type(current);
	node_t *node = new_node(ND_CONST, expect_identifier(current));
	node->data_type = type;
	expect_string(current, "=");
	node->body = parse_expr(current);
	expect_string(current, ";");
	return node;
}

static node_t *parse_param(token_t **current) {
	node_t *type = parse_type(current);
	node_t *node = new_node(ND_VARIABLE, expect_identifier(current));
	node->data_type = type;
	return node;
}

static node_t *parse_params(token_t **current) {
	node_t *node = new_node(ND_PARAM, *current);
	if(equals_string(current, ")")) {
		return node;
	}
	do {
		list_insert(list_end(&node->bodylist), parse_param(current));
	} while(consume_string(current, ","));
	return node;
}

node_t *parse_args(token_t **current) {
	node_t *node = new_node(ND_ARG, *current);
	if(equals_string(current, ")")) {
		return node;
	}
	do {
		list_insert(list_end(&node->bodylist), parse_expr(current));
	} while(consume_string(current, ","));
	return node;
}

/*
	method <name>(<params>) : <type> {
		...
	}

	method operator<op>(<param>) : <type> {
		...
	}
*/

static node_t *parse_method(token_t **current) {
	node_t *node = new_node(ND_METHOD, NULL);

	expect_string(current, "method");

	if(consume_string(current, "operator")) {
		node->token = *current;
		if(!equals_type(current, TK_PUNCTUATION)) {
			error_at(*current, "expected an operator after 'operator'");
		}
		next(current);
	} else {
		node->token = expect_identifier(current);
	}

	expect_string(current, "(");
	node->args = parse_params(current);
	expect_string(current, ")");

	expect_string(current, ":");
	node->data_type = parse_type(current);

	node->body = parse_block(current);

	return node;
}

/*
	class <name><type parameters> [extends <class>] {
		<constants, fields and methods>
	}
*/

static node_t *parse_class(token_t **current) {
	expect_string(current, "class");

	node_t *node = new_node(ND_CLASS, expect_identifier(current));

	node->args = new_node(ND_PARAM, *current);
	if(consume_string(current, "<")) {
		do {
			list_insert(list_end(&node->args->bodylist), new_node(ND_TYPE, expect_identifier(current)));
		} while(consume_string(current, ","));
		expect_string(current, ">");
	}

	if(consume_string(current, "extends")) {
		node->data_type = parse_type(current);
	}

	expect_string(current, "{");

	while(!equals_string(current, "}")) {
		if(equals_string(current, "method")) {
			list_insert(list_end(&node->bodylist), parse_method(current));
		} else if(equals_string(current, "const")) {
			list_insert(list_end(&node->bodylist), parse_const(current));
		} else if(is_declaration(current) || equals_string(current, "static")) {
			list_insert(list_end(&node->bodylist), parse_field(current));
		} else {
			error_at(*current, "expected a field, constant or method but found '%s'", (*current)->type == TK_EOF ? "end of file" : (*current)->data);
		}
	}

	expect_string(current, "}");

	return node;
}

/*
	<type> <name> [= <expr>]
*/

static node_t *parse_declaration(token_t **current) {
	node_t *type = parse_type(current);
	node_t *node = new_node(ND_DECL, expect_identifier(current));
	node->data_type = type;

	if(consume_string(current, "=")) {
		node->body = parse_expr(current);
	}

	return node;
}

static node_t *parse_expr_stmt(token_t **current) {
	node_t *node = new_node(ND_EXPR, *current);
	node->body = parse_expr(current);
	return node;
}

static node_t *parse_stmt(token_t **current) {
	token_t *token = *current;

	if(consume_string(current, "if")) {
		node_t *node = new_node(ND_IF, token);
		expect_string(current, "(");
		node->condition = parse_expr(current);
		expect_string(current, ")");
		node->body = parse_stmt(current);
		if(consume_string(current, "else")) {
			node->alternate = parse_stmt(current);
		}
		return node;
	}

	if(consume_string(current, "while")) {
		node_t *node = new_node(ND_WHILE, token);
		expect_string(current, "(");
		node->condition = parse_expr(current);
		expect_string(current, ")");
		node->body = parse_stmt(current);
		return node;
	}

	if(consume_string(current, "do")) {
		node_t *node = new_node(ND_DO, token);
		node->body = parse_stmt(current);
		expect_string(current, "while");
		expect_string(current, "(");
		node->condition = parse_expr(current);
		expect_string(current, ")");
		expect_string(current, ";");
		return node;
	}

	/* for(<init>; <condition>; <increment>), every part is optional */
	if(consume_string(current, "for")) {
		node_t *node = new_node(ND_FOR, token);

		expect_string(current, "(");

		if(!equals_string(current, ";")) {
			node->init = is_declaration(current) ? parse_declaration(current) : parse_expr_stmt(current);
		}
		expect_string(current, ";");

		if(!equals_string(current, ";")) {
			node->condition = parse_expr(current);
		}
		expect_string(current, ";");

		if(!equals_string(current, ")")) {
			node->increment = parse_expr(current);
		}
		expect_string(current, ")");

		node->body = parse_stmt(current);
		return node;
	}

	/*
		switch(<expr>) {
			case <constant>, ...: <statements>
			default: <statements>
		}

		A case does not fall through into the next one.
	*/
	if(consume_string(current, "switch")) {
		node_t *node = new_node(ND_SWITCH, token);

		expect_string(current, "(");
		node->condition = parse_expr(current);
		expect_string(current, ")");
		expect_string(current, "{");

		while(!consume_string(current, "}")) {
			node_t *label = new_node(ND_CASE, *current);
			label->args = new_node(ND_ARG, *current);

			if(consume_string(current, "case")) {
				do {
					list_insert(list_end(&label->args->bodylist), parse_expr(current));
				} while(consume_string(current, ","));
			} else if(!consume_string(current, "default")) {
				error_at(*current, "expected 'case' or 'default' but found '%s'", (*current)->type == TK_EOF ? "end of file" : (*current)->data);
			}
			expect_string(current, ":");

			label->body = new_node(ND_BLOCK, *current);
			while(!equals_string(current, "case") && !equals_string(current, "default") && !equals_string(current, "}")) {
				if(equals_type(current, TK_EOF)) {
					error_at(node->token, "unterminated switch");
				}
				list_insert(list_end(&label->body->bodylist), parse_stmt(current));
			}

			list_insert(list_end(&node->bodylist), label);
		}
		return node;
	}

	if(consume_string(current, "break")) {
		expect_string(current, ";");
		return new_node(ND_BREAK, token);
	}

	if(consume_string(current, "continue")) {
		expect_string(current, ";");
		return new_node(ND_CONTINUE, token);
	}

	if(consume_string(current, "return")) {
		node_t *node = new_node(ND_RETURN, token);
		if(!equals_string(current, ";")) {
			node->body = parse_expr(current);
		}
		expect_string(current, ";");
		return node;
	}

	if(equals_string(current, "{")) {
		return parse_block(current);
	}

	if(consume_string(current, ";")) {
		return new_node(ND_BLOCK, token);
	}

	if(is_declaration(current)) {
		node_t *node = parse_declaration(current);
		expect_string(current, ";");
		return node;
	}

	node_t *node = parse_expr_stmt(current);
	expect_string(current, ";");
	return node;
}

/*
	imports

	import <Name>; looks for <Name>.chip next to the importing file, then in
	the standard library. Every file is parsed once, so modules can import
	each other freely.
*/

typedef struct module_t {
	list_node_t  node;
	char        *path;
} module_t;

static list_t modules;
static bool   modules_ready = false;

static char *dir_of(const char *path) {
	const char *slash = strrchr(path, '/');
	if(!slash) {
		return xstrdup(".");
	}
	size_t  length = (size_t)(slash - path);
	char   *dir    = xmalloc(length + 1);
	memcpy(dir, path, length);
	dir[length] = '\0';
	return length ? dir : (free(dir), xstrdup("/"));
}

/* the standard library: $CHIP_LIB, else libchip next to the chip binary, else ./libchip */
static const char *library_dir(void) {
	static char dir[PATH_MAX];

	if(dir[0]) {
		return dir;
	}

	const char *env = getenv("CHIP_LIB");
	if(env && *env) {
		snprintf(dir, sizeof(dir), "%s", env);
		return dir;
	}

	char    exe[PATH_MAX];
	ssize_t length = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	if(length > 0) {
		exe[length] = '\0';
		char *exe_dir = dir_of(exe);
		snprintf(dir, sizeof(dir), "%s/libchip", exe_dir);
		free(exe_dir);
		if(access(dir, F_OK) == 0) {
			return dir;
		}
	}

	snprintf(dir, sizeof(dir), "libchip");
	return dir;
}

/* returns false if the file was parsed already */
static bool mark_parsed(const char *path) {
	if(!modules_ready) {
		list_clear(&modules);
		modules_ready = true;
	}

	char  resolved[PATH_MAX];
	char *key = realpath(path, resolved) ? resolved : (char *)path;

	for(list_node_t *i = list_begin(&modules); i != list_end(&modules); i = list_next(i)) {
		if(strcmp(((module_t *)i)->path, key) == 0) {
			return false;
		}
	}

	module_t *module = xcalloc(1, sizeof(module_t));
	module->path = xstrdup(key);
	list_insert(list_end(&modules), module);
	return true;
}

static void parse_file(node_t *program, const char *file, token_t *imported_by);

static void parse_import(node_t *program, token_t **current, const char *file) {
	token_t *keyword = *current;
	expect_string(current, "import");
	token_t *name = expect_identifier(current);
	expect_string(current, ";");

	char *dir = dir_of(file);
	char  path[PATH_MAX];

	snprintf(path, sizeof(path), "%s/%s.chip", dir, name->data);
	if(access(path, R_OK) != 0) {
		snprintf(path, sizeof(path), "%s/%s.chip", library_dir(), name->data);
	}
	free(dir);

	if(access(path, R_OK) != 0) {
		error_at(keyword, "cannot find module %s (looked next to %s and in %s)", name->data, file, library_dir());
	}

	parse_file(program, xstrdup(path), keyword);
}

static void parse_file(node_t *program, const char *file, token_t *imported_by) {
	if(!mark_parsed(file)) {
		return;
	}

	char *input = read_file(file);
	if(!input) {
		if(imported_by) {
			error_at(imported_by, "cannot read %s", file);
		}
		chip_error(NULL, 0, "cannot read %s", file);
	}

	list_t tokens;
	list_clear(&tokens);
	tokenize(file, input, &tokens);
	free(input);

	token_t *current = (token_t *)list_begin(&tokens);

	while(current->type != TK_EOF) {
		if(equals_string(&current, "import")) {
			parse_import(program, &current, file);
		} else if(equals_string(&current, "class")) {
			list_insert(list_end(&program->bodylist), parse_class(&current));
		} else {
			error_at(current, "expected 'import' or 'class' but found '%s'", current->data);
		}
	}
}

node_t *parse_program(const char *file) {
	node_t *program = new_node(ND_PROGRAM, NULL);
	parse_file(program, file, NULL);
	return program;
}
