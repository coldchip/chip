#ifndef INTERPRETER_H
#define INTERPRETER_H

#include "bytecode.h"

/* loads, verifies and runs a program file with the given arguments, returns the process exit status */
int               interpreter(const char *path, int argc, char **argv);

#endif
