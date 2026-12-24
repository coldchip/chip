#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include "sb.h"
#include "tokenize.h"

static token_t *new_token(token_type_t type, char *data, int length, int line) {
	token_t *token = malloc(sizeof(token_t));

	if(!token) {
		return NULL;
	}

	string_builder_t *sb = sb_create();

	int i = 0;
	while(i < length) {
		if(data[i] == '\\') {
			++i;
			switch(data[i]) {
				case 'r': {
					sb_append(sb, "\r");
				}
				break;
				case 'n': {
					sb_append(sb, "\n");
				}
				break;
				case 't': {
					sb_append(sb, "\t");
				}
				break;
				default: {
					fprintf(stderr, "unknown escape character %c\n", data[i]);
					exit(1);
				}
				break;
			}
		} else {
			sb_appendf(sb, "%c", *(data + i));
		}
		++i;
	}

	char *t = sb_concat(sb);
	sb_free(sb);

	token->data = t;
	token->type = type;
	token->line = line;

	return token;
}

token_t *next(token_t **current) {
	*current = (token_t*)list_next((list_node_t*)*current);
	return *current;
}

token_t *prev(token_t **current) {
	*current = (token_t*)list_previous((list_node_t*)*current);
	return *current;
}

bool equals_string(token_t **current, char *data) {
	return (
		(*current)->type != TK_EOF && 
		(*current)->type != TK_STRING && 
		(*current)->type != TK_CHAR && 
		(strcmp((*current)->data, data) == 0)
	);
}

bool equals_type(token_t **current, token_type_t type) {
	return ((*current)->type == type);
}

bool consume_string(token_t **current, char *data) {
	if(equals_string(current, data)) {
		next(current);
		return true;
	}
	return false;
}

bool consume_type(token_t **current, token_type_t type) {
	if(equals_type(current, type)) {
		next(current);
		return true;
	}
	return false;
}

void expect_string(token_t **current, char *data) {
	if(!consume_string(current, data)) {
		printf("expected token '%s'\n", data);
		exit(0);
	}
}

void expect_type(token_t **current, token_type_t type) {
	if(!consume_type(current, type)) {
		printf("expected type '%i'\n", type);
		exit(0);
	}
}

static bool is_identifier(char bit) {
	return ('a' <= bit && bit <= 'z') || ('A' <= bit && bit <= 'Z') || bit == '_';
}

static bool is_numeric(char bit) {
	return (bit >= '0' && bit <= '9');
}

static bool is_number(char bit) {
	return is_numeric(bit) || bit == '.';
}

static bool is_space(char bit) {
	return (bit == '	' || bit == ' ');
}

static bool is_break(char bit) {
	return (bit == 0x0d || bit == 0x0a);
}

static bool is_punctuation(char bit) {
	return (
		bit == '+' || 
		bit == '-' || 
		bit == '*' || 
		bit == '/' ||
		bit == '%' ||
		bit == '=' || 
		bit == '(' ||
		bit == ')' ||
		bit == '{' ||
		bit == '}' ||
		bit == '>' ||
		bit == '<' ||
		bit == ',' ||
		bit == ':' ||
		bit == '[' ||
		bit == ']' ||
		bit == '-' ||
		bit == '&' ||
		bit == '|' ||
		bit == '!' ||
		bit == '~' ||
		bit == '^' ||
		bit == ';'
	);
}

static bool is_joined_punctuation(char first, char second) {
	return (
		(first == '=' && second == '=') ||
		(first == '|' && second == '|') ||
		(first == '&' && second == '&') ||
		(first == '>' && second == '>') ||
		(first == '<' && second == '<')
	);
}

void tokenize(char *input, list_t *tokens) {
	int line = 1;

	while(*input != '\0') {
		if(is_identifier(*input)) {
			char *start = input;
			while(is_identifier(*input) || is_numeric(*input)) {
				input++;
			}

			token_t *token = new_token(TK_IDENTIFIER, start, input - start, line);
			list_insert(list_end(tokens), token);
			continue;
		} else if(is_number(*input)) {
			char *start = input;
			while(is_number(*input)) {
				input++;
			}

			token_t *token = new_token(TK_NUMBER, start, input - start, line);
			list_insert(list_end(tokens), token);
			continue;
		} else if(*input == '\"') {
			input++;

			char *start = input;
			while(*input != '\"' && *input != '\0') {
				input++;
			}

			input++;

			token_t *token = new_token(TK_STRING, start, (input - start) - 1, line);
			list_insert(list_end(tokens), token);
			continue;
		} else if(*input == '\'') {
			input++;

			char *start = input;
			input++;

			input++;

			token_t *token = new_token(TK_CHAR, start, (input - start) - 1, line);
			list_insert(list_end(tokens), token);
			continue;
		} else if(is_space(*input)) {
			input++;
			continue;
		} else if(is_break(*input)) {
			line++;
			input++;
			continue;
		} else if(is_punctuation(*input)) {
			char *start = input;
			input++;
			if(is_joined_punctuation(*start, *input)) {
				input++;
			}

			token_t *token = new_token(TK_PUNCTUATION, start, input - start, line);
			list_insert(list_end(tokens), token);
			continue;
		} else {
			printf("unknown token '%c'\n", *input);
			exit(1);
		}

	}

	token_t *token = new_token(TK_EOF, NULL, 0, line);
	list_insert(list_end(tokens), token);
}