#ifndef INTERPRETER_H
#define INTERPRETER_H

#include "bytecode.h"

/* runs a verified program, returns the process exit status */
int               interpreter_run(chip_program_t *program);

/* loads, verifies and runs a program file */
int               interpreter(const char *path);

#endif
