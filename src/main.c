/*
	chip: runs and disassembles Chip bytecode programs. The compiler is
	chipc, written in Chip (compiler/), which this runs too.
*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bytecode.h"
#include "interpreter.h"

static void usage(const char *program) {
	fprintf(stderr,
		"usage: %s run <program> [arguments...]\n"
		"       %s disasm <program>\n"
		"\n"
		"  run       run a program compiled by chipc; the arguments after it\n"
		"            are the program's\n"
		"  disasm    print the bytecode of a program\n",
		program, program);
	exit(2);
}

int main(int argc, char *argv[]) {
	if(argc < 3) {
		usage(argv[0]);
	}

	if(strcmp(argv[1], "run") == 0) {
		return interpreter(argv[2], argc - 3, argv + 3);
	}

	if(strcmp(argv[1], "disasm") == 0 && argc == 3) {
		chip_program_t program;
		if(!chip_program_read(&program, argv[2])) {
			return 1;
		}
		bool ok = chip_program_disasm(&program, stdout);
		chip_program_free(&program);
		return ok ? 0 : 1;
	}

	usage(argv[0]);
}
