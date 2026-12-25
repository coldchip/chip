#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "chip.h"

static _Noreturn void out_of_memory(void) {
	fprintf(stderr, "error: out of memory\n");
	exit(1);
}

void *xmalloc(size_t size) {
	void *pointer = malloc(size ? size : 1);
	if(!pointer) {
		out_of_memory();
	}
	return pointer;
}

void *xcalloc(size_t count, size_t size) {
	void *pointer = calloc(count ? count : 1, size ? size : 1);
	if(!pointer) {
		out_of_memory();
	}
	return pointer;
}

void *xrealloc(void *pointer, size_t size) {
	pointer = realloc(pointer, size ? size : 1);
	if(!pointer) {
		out_of_memory();
	}
	return pointer;
}

char *xstrdup(const char *s) {
	size_t length = strlen(s) + 1;
	return memcpy(xmalloc(length), s, length);
}

void chip_error(const char *format, ...) {
	va_list args;

	fflush(stdout);
	fprintf(stderr, "error: ");

	va_start(args, format);
	vfprintf(stderr, format, args);
	va_end(args);

	fprintf(stderr, "\n");
	exit(1);
}
