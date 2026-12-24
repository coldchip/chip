#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include "chip.h"
#include "tokenize.h"

/* longest first, so "<<=" wins over "<<" and "<" */
static const char *punctuators[] = {
	"<<=", ">>=",
	"==", "!=", "<=", ">=", "&&", "||", "++", "--", "<<", ">>",
	"+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=",
	"+", "-", "*", "/", "%", "=", "<", ">", "!", "~", "&", "|", "^",
	"(", ")", "{", "}", "[", "]", ",", ";", ":", ".", "?",
};

static const char *keywords[] = {
	"break", "case", "class", "const", "continue", "default", "do", "else",
	"extends", "false", "for", "if", "import", "instanceof", "method", "new",
	"null", "operator", "return", "static", "super", "switch", "syscall", "true",
	"while",
};

bool is_keyword(const char *data) {
	for(size_t i = 0; i < sizeof(keywords) / sizeof(keywords[0]); i++) {
		if(strcmp(data, keywords[i]) == 0) {
			return true;
		}
	}
	return false;
}

static token_t *new_token(token_type_t type, const char *data, int length, const char *file, int line) {
	token_t *token = xcalloc(1, sizeof(token_t));

	token->type   = type;
	token->data   = xmalloc(length + 1);
	token->length = length;
	token->file   = file;
	token->line   = line;

	memcpy(token->data, data, length);
	token->data[length] = '\0';

	return token;
}

token_t *next(token_t **current) {
	if((*current)->type != TK_EOF) {
		*current = (token_t *)list_next((list_node_t *)*current);
	}
	return *current;
}

bool equals_string(token_t **current, const char *data) {
	return ((*current)->type == TK_IDENTIFIER || (*current)->type == TK_PUNCTUATION) && strcmp((*current)->data, data) == 0;
}

bool equals_type(token_t **current, token_type_t type) {
	return (*current)->type == type;
}

bool consume_string(token_t **current, const char *data) {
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

static const char *describe(token_t *token) {
	switch(token->type) {
		case TK_EOF:    return "end of file";
		case TK_STRING: return "string literal";
		case TK_CHAR:   return "character literal";
		default:        return token->data;
	}
}

void expect_string(token_t **current, const char *data) {
	if(!consume_string(current, data)) {
		error_at(*current, "expected '%s' but found '%s'", data, describe(*current));
	}
}

token_t *expect_identifier(token_t **current) {
	token_t *token = *current;
	if(token->type != TK_IDENTIFIER || is_keyword(token->data)) {
		error_at(token, "expected a name but found '%s'", describe(token));
	}
	next(current);
	return token;
}

static bool is_identifier_start(char c) {
	return ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') || c == '_';
}

static bool is_digit(char c) {
	return '0' <= c && c <= '9';
}

static bool is_hex_digit(char c) {
	return is_digit(c) || ('a' <= c && c <= 'f') || ('A' <= c && c <= 'F');
}

static int hex_value(char c) {
	return is_digit(c) ? c - '0' : (c | 0x20) - 'a' + 10;
}

/* decodes one possibly escaped character of a string or char literal */
static char read_char(const char **input, const char *file, int line) {
	const char *p = *input;

	if(*p != '\\') {
		*input = p + 1;
		return *p;
	}

	p++;
	char c;
	switch(*p) {
		case 'n':  c = '\n'; break;
		case 'r':  c = '\r'; break;
		case 't':  c = '\t'; break;
		case '0':  c = '\0'; break;
		case '\\': c = '\\'; break;
		case '\'': c = '\''; break;
		case '"':  c = '"';  break;
		case 'x': {
			if(!is_hex_digit(p[1]) || !is_hex_digit(p[2])) {
				chip_error(file, line, "\\x needs two hex digits");
			}
			c = (char)(hex_value(p[1]) * 16 + hex_value(p[2]));
			p += 2;
		}
		break;
		default: {
			if(*p == '\0' || *p == '\n') {
				chip_error(file, line, "unterminated literal");
			}
			chip_error(file, line, "unknown escape sequence '\\%c'", *p);
		}
	}

	*input = p + 1;
	return c;
}

void tokenize(const char *file, const char *input, list_t *tokens) {
	int   line     = 1;
	int   capacity = 64;
	char *buffer   = xmalloc(capacity);

	while(*input != '\0') {
		const char *start = input;

		if(*input == '\n') {
			line++;
			input++;
		} else if(*input == ' ' || *input == '\t' || *input == '\r' || *input == '\f' || *input == '\v') {
			input++;
		} else if(input[0] == '/' && input[1] == '/') {
			while(*input != '\0' && *input != '\n') {
				input++;
			}
		} else if(input[0] == '/' && input[1] == '*') {
			int first_line = line;
			input += 2;
			while(!(input[0] == '*' && input[1] == '/')) {
				if(*input == '\0') {
					chip_error(file, first_line, "unterminated comment");
				}
				if(*input == '\n') {
					line++;
				}
				input++;
			}
			input += 2;
		} else if(is_identifier_start(*input)) {
			while(is_identifier_start(*input) || is_digit(*input)) {
				input++;
			}
			list_insert(list_end(tokens), new_token(TK_IDENTIFIER, start, input - start, file, line));
		} else if(is_digit(*input)) {
			if(input[0] == '0' && (input[1] == 'x' || input[1] == 'X')) {
				input += 2;
				while(is_hex_digit(*input)) {
					input++;
				}
				if(input - start == 2) {
					chip_error(file, line, "hex literal needs digits");
				}
			} else if(input[0] == '0' && (input[1] == 'b' || input[1] == 'B')) {
				input += 2;
				while(*input == '0' || *input == '1') {
					input++;
				}
				if(input - start == 2) {
					chip_error(file, line, "binary literal needs digits");
				}
			} else {
				while(is_digit(*input)) {
					input++;
				}
				/* fraction only if a digit follows the dot, so "1.foo" stays a member access */
				if(input[0] == '.' && is_digit(input[1])) {
					input++;
					while(is_digit(*input)) {
						input++;
					}
				}
			}
			if(is_identifier_start(*input) || is_digit(*input)) {
				chip_error(file, line, "invalid number '%.*s'", (int)(input - start + 1), start);
			}
			list_insert(list_end(tokens), new_token(TK_NUMBER, start, input - start, file, line));
		} else if(*input == '"') {
			int length = 0;
			input++;
			while(*input != '"') {
				if(*input == '\0' || *input == '\n') {
					chip_error(file, line, "unterminated string");
				}
				if(length + 1 >= capacity) {
					capacity *= 2;
					buffer = xrealloc(buffer, capacity);
				}
				buffer[length++] = read_char(&input, file, line);
			}
			input++;
			list_insert(list_end(tokens), new_token(TK_STRING, buffer, length, file, line));
		} else if(*input == '\'') {
			input++;
			if(*input == '\'' || *input == '\0' || *input == '\n') {
				chip_error(file, line, "empty character literal");
			}
			char c = read_char(&input, file, line);
			if(*input != '\'') {
				chip_error(file, line, "character literal must contain exactly one character");
			}
			input++;
			list_insert(list_end(tokens), new_token(TK_CHAR, &c, 1, file, line));
		} else {
			size_t i;
			for(i = 0; i < sizeof(punctuators) / sizeof(punctuators[0]); i++) {
				size_t length = strlen(punctuators[i]);
				if(strncmp(input, punctuators[i], length) == 0) {
					input += length;
					break;
				}
			}
			if(i == sizeof(punctuators) / sizeof(punctuators[0])) {
				if((unsigned char)*input < 32 || (unsigned char)*input > 126) {
					chip_error(file, line, "unexpected character 0x%02x", (unsigned char)*input);
				}
				chip_error(file, line, "unexpected character '%c'", *input);
			}
			list_insert(list_end(tokens), new_token(TK_PUNCTUATION, start, input - start, file, line));
		}
	}

	free(buffer);

	list_insert(list_end(tokens), new_token(TK_EOF, "", 0, file, line));
}
