CC      ?= cc
AR      ?= ar
CFLAGS  ?= -O2 -g
CFLAGS  += -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Wno-unused-parameter
LDLIBS  += -lm

# the runtime is linked into every native executable, so it is built for size
RTFLAGS  = -Os -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Wno-unused-parameter \
           -ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables \
           -fno-unwind-tables -fno-stack-protector -fno-ident -fno-plt

COMPILER_SRC = src/main.c src/chip.c src/list.c src/tokenize.c src/parse.c src/parse_expr.c \
               src/type.c src/varscope.c src/semantic.c src/codegen.c src/optimize.c \
               src/bytecode.c src/interpreter.c src/runtime.c src/runtime_math.c
NATIVE_SRC   = src/native.c src/chip.c src/bytecode.c
RUNTIME_SRC  = src/runtime.c src/runtime_math.c src/runtime_native.c

HEADERS      = $(wildcard src/*.h)

all: chip chip-native libchiprt.a

# compiler and interpreter
chip: $(COMPILER_SRC) $(HEADERS)
	$(CC) $(CFLAGS) $(COMPILER_SRC) -o $@ $(LDLIBS)

# bytecode to x86-64 native compiler
chip-native: $(NATIVE_SRC) $(HEADERS)
	$(CC) $(CFLAGS) $(NATIVE_SRC) -o $@ $(LDLIBS)

# runtime linked into native executables
build/rt/%.o: src/%.c $(HEADERS)
	@mkdir -p build/rt
	$(CC) $(RTFLAGS) -c $< -o $@

libchiprt.a: $(patsubst src/%.c,build/rt/%.o,$(RUNTIME_SRC))
	rm -f $@
	$(AR) rcs $@ $^

test: all
	@sh tests/run.sh

clean:
	rm -rf chip chip-native libchiprt.a build a.out a.native

.PHONY: all test clean
