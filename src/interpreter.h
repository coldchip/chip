#ifndef INTERPRETER_H
#define INTERPRETER_H

#include "bytecode.h"

/* runs a verified program with the given arguments, returns the process exit status */
int               interpreter_run(chip_program_t *program, int argc, char **argv);

/* loads, verifies and runs a program file */
int               interpreter(const char *path, int argc, char **argv);

#endif
