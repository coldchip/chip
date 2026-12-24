/*
	shared helpers
*/
#ifndef CHIP_H
#define CHIP_H

#include <stdbool.h>
#include <stddef.h>

void              *xmalloc(size_t size);
void              *xcalloc(size_t count, size_t size);
void              *xrealloc(void *pointer, size_t size);
char              *xstrdup(const char *s);

/* reads a whole file, NULL if it can not be read */
char              *read_file(const char *path);

/* prints "file:line: error: ..." and exits with status 1 */
_Noreturn void     chip_error(const char *file, int line, const char *format, ...)
                   __attribute__((format(printf, 3, 4)));

#endif
