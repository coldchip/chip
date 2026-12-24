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

char *read_file(const char *path) {
	FILE *fp = fopen(path, "rb");
	if(!fp) {
		return NULL;
	}

	size_t  capacity = 4096;
	size_t  length   = 0;
	char   *data     = xmalloc(capacity);
	size_t  n;

	while((n = fread(data + length, 1, capacity - length - 1, fp)) > 0) {
		length += n;
		if(capacity - length - 1 == 0) {
			capacity *= 2;
			data = xrealloc(data, capacity);
		}
	}

	bool failed = ferror(fp);
	fclose(fp);

	if(failed) {
		free(data);
		return NULL;
	}

	data[length] = '\0';
	return data;
}

void chip_error(const char *file, int line, const char *format, ...) {
	va_list args;

	fflush(stdout);
	if(file) {
		fprintf(stderr, "%s:%d: ", file, line);
	}
	fprintf(stderr, "error: ");

	va_start(args, format);
	vfprintf(stderr, format, args);
	va_end(args);

	fprintf(stderr, "\n");
	exit(1);
}
