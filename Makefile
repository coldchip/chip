CC      ?= cc
AR      ?= ar
CFLAGS  ?= -O2 -g
CFLAGS  += -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Wno-unused-parameter
LDLIBS  += -lm -ldl

# the runtime is linked into every native executable, so it is built for size
RTFLAGS  = -Os -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Wno-unused-parameter \
           -ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables \
           -fno-unwind-tables -fno-stack-protector -fno-ident -fno-plt

VM_SRC       = src/main.c src/chip.c src/bytecode.c src/interpreter.c src/runtime.c src/runtime_math.c src/runtime_window.c
NATIVE_SRC   = src/native.c src/chip.c src/bytecode.c
RUNTIME_SRC  = src/runtime.c src/runtime_math.c src/runtime_window.c src/runtime_native.c

HEADERS      = $(wildcard src/*.h)
CHIP_SOURCES = $(wildcard compiler/*.chip) $(wildcard libchip/*.chip)
GAME_SOURCES = $(wildcard games/minicraft/*.chip) $(wildcard libchip/*.chip)
FPS_SOURCES  = $(wildcard games/fps/*.chip) $(wildcard libchip/*.chip)

all: chip chip-native libchiprt.a chipc

# the virtual machine: interpreter and disassembler
chip: $(VM_SRC) $(HEADERS)
	$(CC) $(CFLAGS) $(VM_SRC) -o $@ $(LDLIBS)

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

# chipc, the compiler, written in Chip. The seed, bootstrap/chipc.bin, is
# chipc as an earlier version compiled it: it compiles the sources to
# stage 1, which compiles them again to chipc.bin, compiled by itself.
build/stage1.bin: chip bootstrap/chipc.bin $(CHIP_SOURCES)
	@mkdir -p build
	./chip run bootstrap/chipc.bin compiler/Main.chip -o $@

chipc.bin: build/stage1.bin
	./chip run build/stage1.bin compiler/Main.chip -o $@

chipc: chipc.bin chip-native libchiprt.a
	./chip-native chipc.bin -o $@

# chipc compiled by itself compiles itself to the same bytecode
bootstrap: chipc.bin
	@mkdir -p build/bootstrap
	./chip run chipc.bin compiler/Main.chip -o build/bootstrap/stage3.bin
	cmp chipc.bin build/bootstrap/stage3.bin
	@echo "bootstrap ok: chipc compiles itself to the same bytecode"

# makes the current chipc the seed, for when the compiler starts using a
# language feature the seed does not know or the bytecode format changes
seed: bootstrap
	cp chipc.bin bootstrap/chipc.bin

# Minicraft, ported from Java: make minicraft, then run games/minicraft/minicraft
games/minicraft/minicraft.bin: chipc $(GAME_SOURCES)
	./chipc games/minicraft/Main.chip -o $@

games/minicraft/minicraft: games/minicraft/minicraft.bin chip-native libchiprt.a
	./chip-native games/minicraft/minicraft.bin -o $@

minicraft: games/minicraft/minicraft

# Chipcraft, a ray traced world of blocks: make fps, then run games/fps/fps
games/fps/fps.bin: chipc $(FPS_SOURCES)
	./chipc games/fps/Main.chip -o $@

games/fps/fps: games/fps/fps.bin chip-native libchiprt.a
	./chip-native games/fps/fps.bin -o $@

fps: games/fps/fps

test: all
	@sh tests/run.sh

clean:
	rm -rf chip chip-native libchiprt.a chipc chipc.bin build a.out a.native games/minicraft/minicraft games/minicraft/minicraft.bin \
	      games/fps/fps games/fps/fps.bin

.PHONY: all bootstrap seed minicraft fps test clean
