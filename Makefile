CC      ?= cc
AR      ?= ar
CFLAGS  ?= -O2 -g
CFLAGS  += -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Wno-unused-parameter
LDLIBS  += -lm

COMPILER_SRC = src/main.c src/chip.c src/list.c src/tokenize.c src/parse.c src/parse_expr.c \
               src/type.c src/varscope.c src/semantic.c src/codegen.c src/optimize.c \
               src/bytecode.c src/interpreter.c src/runtime.c src/runtime_math.c

HEADERS      = $(wildcard src/*.h)

all: chip

# compiler and interpreter
chip: $(COMPILER_SRC) $(HEADERS)
	$(CC) $(CFLAGS) $(COMPILER_SRC) -o $@ $(LDLIBS)

clean:
	rm -rf chip build a.out

.PHONY: all clean
