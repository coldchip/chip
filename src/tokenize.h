#ifndef TOKENIZE_H
#define TOKENIZE_H

#include <stdbool.h>
#include "list.h"

typedef enum {
	TK_IDENTIFIER,
	TK_NUMBER,
	TK_CHAR,
	TK_STRING,
	TK_PUNCTUATION,
	TK_EOF
} token_type_t;

typedef struct token_t {
	list_node_t   node;
	token_type_t  type;
	char         *data;     /* source text; for strings and chars the unescaped value */
	int           length;   /* length of data, strings may contain '\0' */
	const char   *file;
	int           line;
} token_t;

#define error_at(token, ...) chip_error((token)->file, (token)->line, __VA_ARGS__)

token_t           *next(token_t **current);
bool               equals_string(token_t **current, const char *data);
bool               equals_type(token_t **current, token_type_t type);
bool               consume_string(token_t **current, const char *data);
bool               consume_type(token_t **current, token_type_t type);
void               expect_string(token_t **current, const char *data);
token_t           *expect_identifier(token_t **current);

bool               is_keyword(const char *data);

void               tokenize(const char *file, const char *input, list_t *tokens);

#endif
