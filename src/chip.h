/*
	shared helpers
*/
#ifndef CHIP_H
#define CHIP_H

#include <stddef.h>

void              *xmalloc(size_t size);
void              *xcalloc(size_t count, size_t size);
void              *xrealloc(void *pointer, size_t size);
char              *xstrdup(const char *s);

/* prints "error: ..." and exits with status 1 */
_Noreturn void     chip_error(const char *format, ...) __attribute__((format(printf, 1, 2)));

#endif
