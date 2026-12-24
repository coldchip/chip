CC      ?= cc
AR      ?= ar
CFLAGS  ?= -O2 -g
CFLAGS  += -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Wno-unused-parameter
LDLIBS  += -lm -ldl

# the runtime is linked into every native executable, so it is built for size
RTFLAGS  = -Os -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Wno-unused-parameter \
           -ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables \
           -fno-unwind-tables -fno-stack-protector -fno-ident -fno-plt

COMPILER_SRC = src/main.c src/chip.c src/list.c src/tokenize.c src/parse.c src/parse_expr.c \
               src/type.c src/varscope.c src/semantic.c src/codegen.c src/optimize.c \
               src/bytecode.c src/interpreter.c src/runtime.c src/runtime_math.c src/runtime_window.c
NATIVE_SRC   = src/native.c src/chip.c src/bytecode.c
RUNTIME_SRC  = src/runtime.c src/runtime_math.c src/runtime_window.c src/runtime_native.c

HEADERS      = $(wildcard src/*.h)
CHIP_SOURCES = $(wildcard compiler/*.chip) $(wildcard libchip/*.chip)
GAME_SOURCES = $(wildcard games/minicraft/*.chip) $(wildcard libchip/*.chip)
FPS_SOURCES  = $(wildcard games/fps/*.chip) $(wildcard libchip/*.chip)

all: chip chip-native libchiprt.a chipc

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

# chipc, the compiler written in Chip: built by the C compiler, then natively
chipc.bin: chip $(CHIP_SOURCES)
	./chip compile compiler/Main.chip -o $@

chipc: chipc.bin chip-native libchiprt.a
	./chip-native chipc.bin -o $@

# chipc compiles itself twice, every stage must produce the same bytecode
bootstrap: chipc.bin
	@mkdir -p build/bootstrap
	./chip run chipc.bin compiler/Main.chip -o build/bootstrap/stage2.bin
	./chip run build/bootstrap/stage2.bin compiler/Main.chip -o build/bootstrap/stage3.bin
	cmp chipc.bin build/bootstrap/stage2.bin
	cmp build/bootstrap/stage2.bin build/bootstrap/stage3.bin
	@echo "bootstrap ok: chipc compiles itself to the same bytecode as chip compile"

# Minicraft, ported from Java: make minicraft, then run games/minicraft/minicraft
games/minicraft/minicraft.bin: chip $(GAME_SOURCES)
	./chip compile games/minicraft/Main.chip -o $@

games/minicraft/minicraft: games/minicraft/minicraft.bin chip-native libchiprt.a
	./chip-native games/minicraft/minicraft.bin -o $@

minicraft: games/minicraft/minicraft

# Outpost 9, a first person shooter: make fps, then run games/fps/fps
games/fps/fps.bin: chip $(FPS_SOURCES)
	./chip compile games/fps/Main.chip -o $@

games/fps/fps: games/fps/fps.bin chip-native libchiprt.a
	./chip-native games/fps/fps.bin -o $@

fps: games/fps/fps

test: all
	@sh tests/run.sh

clean:
	rm -rf chip chip-native libchiprt.a chipc chipc.bin build a.out a.native games/minicraft/minicraft games/minicraft/minicraft.bin \
	      games/fps/fps games/fps/fps.bin

.PHONY: all bootstrap minicraft fps test clean
