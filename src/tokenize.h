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
	list_node_t node;
	token_type_t type;
	char *data;
	int line;
} token_t;

static token_t      *new_token(token_type_t type, char *data, int length, int line);

token_t             *next(token_t **token);
token_t             *prev(token_t **current);
bool               equals_string(token_t **current, char *data);
bool               equals_type(token_t **current, token_type_t type);
bool               consume_string(token_t **current, char *data);
bool               consume_type(token_t **current, token_type_t type);
void               expect_string(token_t **current, char *data);
void               expect_type(token_t **current, token_type_t type);

static bool        is_identifier(char bit);
static bool        is_numeric(char bit);
static bool        is_number(char bit);
static bool        is_space(char bit);
static bool        is_break(char bit);
static bool        is_punctuation(char bit);
static bool        is_joined_punctuation(char first, char second);
void               tokenize(char *input, list_t *tokens);

#endif