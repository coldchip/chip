/*
	Chip bytecode: instruction set, file format, verifier and disassembler.

	Instructions are one opcode byte, optionally followed by a single operand
	encoded as a signed LEB128 integer (1 to 10 bytes, small values are
	short). Jump operands are byte offsets from the start of the method,
	call operands are method indices, new, instanceof and checkcast take a
	class index and getstatic/putstatic a static field index.

	The machine is a stack machine. Every value is a 16-byte slot that holds
	an int, a float or an object reference; references are tagged so the
	garbage collector can find them. Each call gets a frame of local slots:
	slot 0 is 'this', followed by the parameters and then the locals. The
	operand stack sits right above the locals.

	The verifier (chip_method_decode) proves that the operand stack depth
	is the same on every path into each instruction, so the depth at every
	instruction is a compile-time constant. The interpreter uses that to
	size frames and the native compiler uses it to give every stack entry a
	fixed address.

	Classes are listed parents first, in depth-first order, so the classes
	that extend a class come right after it: an object is an instance of
	class C when its class index is in [C, C.last]. A class's vtable maps
	virtual slots to methods; callvirt calls the method in the object's
	vtable at the slot of the method it names. Static fields are slots of
	their own, numbered across the whole program.

	A program file contains (all integers little-endian u32):

		magic "\x7f" "CHIP" 0 0 0, version, entry method, method count,
		constant count, class count, static field count, code size
		methods:   name length, name, code offset, code size,
		           parameter count (including 'this'), local count,
		           virtual slot (CHIP_NONE if not virtual)
		constants: length, bytes
		classes:   name length, name, parent (CHIP_NONE for none), field
		           count (including inherited ones), vtable size, vtable
		           (method indices, CHIP_NONE for methods never called)
		code:      code size bytes
*/

#ifndef BYTECODE_H
#define BYTECODE_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#define CHIP_MAGIC        "\x7f" "CHIP\0\0\0"
#define CHIP_MAGIC_SIZE   8
#define CHIP_VERSION      3

#define CHIP_MAX_LOCALS   65535
#define CHIP_MAX_STACK    65535
#define CHIP_MAX_FIELDS   65535
#define CHIP_MAX_CLASSES  65535
#define CHIP_MAX_STATICS  65535

#define CHIP_NONE         0xffffffffu   /* no parent class, virtual slot or method */

/*
	DEFINE_OP(name, mnemonic, has operand, pops, pushes)

	A pop count of -1 means the count depends on the operand: 'call' and
	'callvirt' pop the callee's parameters and 'syscall' pops the syscall's
	arguments.

	Stack effects, top of stack on the right:
		dup_x1   a b     -> b a b
		dup_x2   a b c   -> c a b c
		dup2     a b     -> a b a b
		putfield obj v   -> (obj.field = v)
		checkcast obj    -> obj (stops unless obj is null or an instance)
		astore   arr i v -> (arr[i] = v)
		jz/jnz   v       -> (jump if v is zero / not zero)
*/
#define CHIP_OPCODES \
	DEFINE_OP(OP_NOP,      "nop",      false,  0, 0) \
	/* constants */ \
	DEFINE_OP(OP_PUSH,     "push",     true,   0, 1) \
	DEFINE_OP(OP_PUSH_0,   "push_0",   false,  0, 1) \
	DEFINE_OP(OP_PUSH_1,   "push_1",   false,  0, 1) \
	DEFINE_OP(OP_PUSH_2,   "push_2",   false,  0, 1) \
	DEFINE_OP(OP_PUSH_3,   "push_3",   false,  0, 1) \
	DEFINE_OP(OP_PUSH_4,   "push_4",   false,  0, 1) \
	DEFINE_OP(OP_PUSH_5,   "push_5",   false,  0, 1) \
	DEFINE_OP(OP_FPUSH,    "fpush",    true,   0, 1) \
	DEFINE_OP(OP_LDC,      "ldc",      true,   0, 1) \
	/* stack */ \
	DEFINE_OP(OP_POP,      "pop",      false,  1, 0) \
	DEFINE_OP(OP_DUP,      "dup",      false,  1, 2) \
	DEFINE_OP(OP_DUP_X1,   "dup_x1",   false,  2, 3) \
	DEFINE_OP(OP_DUP_X2,   "dup_x2",   false,  3, 4) \
	DEFINE_OP(OP_DUP2,     "dup2",     false,  2, 4) \
	/* locals */ \
	DEFINE_OP(OP_LOAD,     "load",     true,   0, 1) \
	DEFINE_OP(OP_LOAD_0,   "load_0",   false,  0, 1) \
	DEFINE_OP(OP_LOAD_1,   "load_1",   false,  0, 1) \
	DEFINE_OP(OP_LOAD_2,   "load_2",   false,  0, 1) \
	DEFINE_OP(OP_LOAD_3,   "load_3",   false,  0, 1) \
	DEFINE_OP(OP_LOAD_4,   "load_4",   false,  0, 1) \
	DEFINE_OP(OP_LOAD_5,   "load_5",   false,  0, 1) \
	DEFINE_OP(OP_STORE,    "store",    true,   1, 0) \
	DEFINE_OP(OP_STORE_0,  "store_0",  false,  1, 0) \
	DEFINE_OP(OP_STORE_1,  "store_1",  false,  1, 0) \
	DEFINE_OP(OP_STORE_2,  "store_2",  false,  1, 0) \
	DEFINE_OP(OP_STORE_3,  "store_3",  false,  1, 0) \
	DEFINE_OP(OP_STORE_4,  "store_4",  false,  1, 0) \
	DEFINE_OP(OP_STORE_5,  "store_5",  false,  1, 0) \
	/* integer arithmetic (64-bit, wrapping) */ \
	DEFINE_OP(OP_ADD,      "add",      false,  2, 1) \
	DEFINE_OP(OP_SUB,      "sub",      false,  2, 1) \
	DEFINE_OP(OP_MUL,      "mul",      false,  2, 1) \
	DEFINE_OP(OP_DIV,      "div",      false,  2, 1) \
	DEFINE_OP(OP_MOD,      "mod",      false,  2, 1) \
	DEFINE_OP(OP_NEG,      "neg",      false,  1, 1) \
	DEFINE_OP(OP_AND,      "and",      false,  2, 1) \
	DEFINE_OP(OP_OR,       "or",       false,  2, 1) \
	DEFINE_OP(OP_XOR,      "xor",      false,  2, 1) \
	DEFINE_OP(OP_NOT,      "not",      false,  1, 1) \
	DEFINE_OP(OP_SHL,      "shl",      false,  2, 1) \
	DEFINE_OP(OP_SHR,      "shr",      false,  2, 1) \
	/* float arithmetic (IEEE 754 double) */ \
	DEFINE_OP(OP_FADD,     "fadd",     false,  2, 1) \
	DEFINE_OP(OP_FSUB,     "fsub",     false,  2, 1) \
	DEFINE_OP(OP_FMUL,     "fmul",     false,  2, 1) \
	DEFINE_OP(OP_FDIV,     "fdiv",     false,  2, 1) \
	DEFINE_OP(OP_FMOD,     "fmod",     false,  2, 1) \
	DEFINE_OP(OP_FNEG,     "fneg",     false,  1, 1) \
	/* comparisons, push 1 or 0 */ \
	DEFINE_OP(OP_EQ,       "eq",       false,  2, 1) \
	DEFINE_OP(OP_NE,       "ne",       false,  2, 1) \
	DEFINE_OP(OP_LT,       "lt",       false,  2, 1) \
	DEFINE_OP(OP_LE,       "le",       false,  2, 1) \
	DEFINE_OP(OP_GT,       "gt",       false,  2, 1) \
	DEFINE_OP(OP_GE,       "ge",       false,  2, 1) \
	DEFINE_OP(OP_FEQ,      "feq",      false,  2, 1) \
	DEFINE_OP(OP_FNE,      "fne",      false,  2, 1) \
	DEFINE_OP(OP_FLT,      "flt",      false,  2, 1) \
	DEFINE_OP(OP_FLE,      "fle",      false,  2, 1) \
	DEFINE_OP(OP_FGT,      "fgt",      false,  2, 1) \
	DEFINE_OP(OP_FGE,      "fge",      false,  2, 1) \
	/* conversions */ \
	DEFINE_OP(OP_I2F,      "i2f",      false,  1, 1) \
	DEFINE_OP(OP_F2I,      "f2i",      false,  1, 1) /* truncates, NaN and out of range give INT64_MIN */ \
	DEFINE_OP(OP_I2C,      "i2c",      false,  1, 1) /* keeps the low 8 bits */ \
	DEFINE_OP(OP_R2I,      "r2i",      false,  1, 1) /* reference to its address, null is 0 */ \
	/* control flow */ \
	DEFINE_OP(OP_JMP,      "jmp",      true,   0, 0) \
	DEFINE_OP(OP_JZ,       "jz",       true,   1, 0) \
	DEFINE_OP(OP_JNZ,      "jnz",      true,   1, 0) \
	DEFINE_OP(OP_CALL,     "call",     true,  -1, 1) \
	DEFINE_OP(OP_CALLVIRT, "callvirt", true,  -1, 1) \
	DEFINE_OP(OP_RET,      "ret",      false,  1, 0) \
	DEFINE_OP(OP_SYSCALL,  "syscall",  true,  -1, 1) \
	/* objects and arrays */ \
	DEFINE_OP(OP_NEW,      "new",      true,   0, 1) \
	DEFINE_OP(OP_GETFIELD, "getfield", true,   1, 1) \
	DEFINE_OP(OP_PUTFIELD, "putfield", true,   2, 0) \
	DEFINE_OP(OP_GETSTATIC, "getstatic", true, 0, 1) \
	DEFINE_OP(OP_PUTSTATIC, "putstatic", true, 1, 0) \
	DEFINE_OP(OP_NEWARRAY, "newarray", true,   1, 1) \
	DEFINE_OP(OP_ALOAD,    "aload",    false,  2, 1) \
	DEFINE_OP(OP_ASTORE,   "astore",   false,  3, 0) \
	DEFINE_OP(OP_BALOAD,   "baload",   false,  2, 1) \
	DEFINE_OP(OP_BASTORE,  "bastore",  false,  3, 0) \
	DEFINE_OP(OP_ALEN,     "alen",     false,  1, 1) \
	DEFINE_OP(OP_INSTANCEOF, "instanceof", true, 1, 1) \
	DEFINE_OP(OP_CHECKCAST, "checkcast", true, 1, 1)

#define DEFINE_OP(name, mnemonic, operand, pops, pushes) name,
typedef enum {
	CHIP_OPCODES
	OP_COUNT
} opcode_t;
#undef DEFINE_OP

/*
	Element kinds for OP_NEWARRAY. char[] stores one byte per element and is
	accessed with baload/bastore, every other array stores slots and is
	accessed with aload/astore.
*/
#define ARRAY_BYTES 0
#define ARRAY_SLOTS 1

/*
	DEFINE_SYSCALL(number, name, argument count, runtime function). The
	arguments are pushed left to right and every syscall pushes exactly one
	result. Syscall N is implemented by chip_sys_<function> in runtime.c.
*/
#define CHIP_SYSCALLS \
	DEFINE_SYSCALL(1, SYS_PRINT_INT, 1, print_int) /* (int n): print n and a newline */ \
	DEFINE_SYSCALL(2, SYS_PUTCHAR, 1, putchar) /* (char c): write c to stdout */ \
	DEFINE_SYSCALL(3, SYS_PRINT, 3, print) /* (char[] s, int offset, int length): write part of s to stdout */ \
	DEFINE_SYSCALL(13, SYS_CLOCK_START, 0, clock_start) /* start the stopwatch */ \
	DEFINE_SYSCALL(14, SYS_CLOCK_ELAPSED, 0, clock_elapsed) /* float seconds since SYS_CLOCK_START */ \
	DEFINE_SYSCALL(15, SYS_NANO_TIME, 0, nano_time) /* nanoseconds of a monotonic clock */ \
	DEFINE_SYSCALL(16, SYS_SLEEP, 1, sleep) /* (int milliseconds): pause the program */ \
	DEFINE_SYSCALL(33, SYS_RAND, 0, rand) /* pseudo random int >= 0 */ \
	DEFINE_SYSCALL(60, SYS_SOCKET, 0, socket) /* new TCP socket fd */ \
	DEFINE_SYSCALL(61, SYS_BIND, 3, bind) /* (fd, char[] ip, port): bind and listen, 1 on success */ \
	DEFINE_SYSCALL(62, SYS_ACCEPT, 1, accept) /* (fd): accept a client fd */ \
	DEFINE_SYSCALL(63, SYS_READ, 3, read) /* (fd, char[] buffer, size): bytes read */ \
	DEFINE_SYSCALL(64, SYS_WRITE, 3, write) /* (fd, char[] buffer, size): bytes written */ \
	DEFINE_SYSCALL(65, SYS_CLOSE, 1, close) /* (fd) */ \
	DEFINE_SYSCALL(6969, SYS_EXIT, 1, exit) /* (code): exit the program */ \
	DEFINE_SYSCALL(70, SYS_OPEN, 2, open) /* (char[] path, mode): fd, -1 on error; mode 0 read, 1 write (create, truncate), 2 append */ \
	DEFINE_SYSCALL(71, SYS_ARGC, 0, argc) /* number of program arguments */ \
	DEFINE_SYSCALL(72, SYS_ARG, 1, arg) /* (int i): program argument i as a char[] */ \
	DEFINE_SYSCALL(73, SYS_GETENV, 1, getenv) /* (char[] name): the variable as a char[], null if unset */ \
	DEFINE_SYSCALL(74, SYS_REALPATH, 1, realpath) /* (char[] path): absolute path with links resolved, null if missing */ \
	DEFINE_SYSCALL(75, SYS_PARSE_FLOAT, 1, parse_float) /* (char[] text): the float it spells, like C strtod */ \
	DEFINE_SYSCALL(76, SYS_PANIC, 1, panic) /* (char[] message): stop with a runtime error */ \
	DEFINE_SYSCALL(77, SYS_FLOAT_BITS, 1, float_bits) /* (float f): its IEEE 754 bits as an int */ \
	DEFINE_SYSCALL(80, SYS_WINDOW_OPEN, 4, window_open) /* (char[] title, width, height, scale): 1 if a window opened */ \
	DEFINE_SYSCALL(81, SYS_WINDOW_DRAW, 1, window_draw) /* (int[] pixels): show width * height 0xRRGGBB pixels */ \
	DEFINE_SYSCALL(82, SYS_WINDOW_EVENT, 0, window_event) /* next event: key code if pressed, -code if released, 0 if none */ \
	DEFINE_SYSCALL(83, SYS_WINDOW_CLOSE, 0, window_close) /* close the window */ \
	DEFINE_SYSCALL(90, SYS_SQRT, 1, sqrt) /* (float x): its square root */ \
	DEFINE_SYSCALL(91, SYS_SIN, 1, sin) /* (float x): sine of x radians */ \
	DEFINE_SYSCALL(92, SYS_COS, 1, cos) /* (float x): cosine of x radians */ \
	DEFINE_SYSCALL(93, SYS_ATAN2, 2, atan2) /* (float y, float x): angle of (x, y) in radians */ \
	DEFINE_SYSCALL(94, SYS_EXP, 1, exp) /* (float x): e to the x */ \
	DEFINE_SYSCALL(95, SYS_LOG, 1, log) /* (float x): natural logarithm */ \
	DEFINE_SYSCALL(96, SYS_POW, 2, pow) /* (float x, float y): x to the y */ \
	DEFINE_SYSCALL(97, SYS_FLOOR, 1, floor) /* (float x): largest integer value not above x */ \
	DEFINE_SYSCALL(8000, SYS_ARRAY_COPY, 5, array_copy) /* (dst, dst offset, src, src offset, length) */ \
	DEFINE_SYSCALL(34555, SYS_GC, 0, gc) /* run the garbage collector */ \
	DEFINE_SYSCALL(34569, SYS_READ_LINE, 2, read_line) /* (char[] buffer, size): read a line from stdin, length without newline */ \
	DEFINE_SYSCALL(49935, SYS_FLOAT_TO_STRING, 2, float_to_string) /* (float f, char[] buffer): length written */

#define DEFINE_SYSCALL(number, name, argc, function) name = number,
typedef enum {
	CHIP_SYSCALLS
} syscall_t;
#undef DEFINE_SYSCALL

typedef struct chip_opcode_info_t {
	const char *mnemonic;
	bool        has_operand;
	int         pops;
	int         pushes;
} chip_opcode_info_t;

extern const chip_opcode_info_t chip_opcodes[OP_COUNT];

typedef struct chip_method_t {
	char     *name;
	uint32_t  code_offset;
	uint32_t  code_size;
	uint32_t  nparams;      /* including 'this' */
	uint32_t  nlocals;      /* local slots, >= nparams */
	uint32_t  vslot;        /* virtual slot, CHIP_NONE if it is never called through a vtable */
	uint32_t  max_stack;    /* computed by chip_method_decode, not stored */
} chip_method_t;

typedef struct chip_constant_t {
	uint32_t  length;
	char     *data;
} chip_constant_t;

typedef struct chip_class_t {
	char     *name;
	uint32_t  parent;       /* index of the class it extends, CHIP_NONE for none */
	uint32_t  nfields;      /* including the inherited fields, which come first */
	uint32_t  nvtable;
	uint32_t *vtable;       /* virtual slot -> method index, CHIP_NONE if never called */
	uint32_t  last;         /* computed on load: its last descendant, itself if none */
} chip_class_t;

typedef struct chip_program_t {
	uint32_t          entry;
	uint32_t          nmethods;
	chip_method_t    *methods;
	uint32_t          nconstants;
	chip_constant_t  *constants;
	uint32_t          nclasses;
	chip_class_t     *classes;
	uint32_t          nstatics;
	uint32_t          code_size;
	uint8_t          *code;
} chip_program_t;

typedef struct chip_insn_t {
	opcode_t  op;
	int64_t   operand;
	uint32_t  addr;       /* byte offset in the method */
	uint32_t  size;       /* encoded size in bytes */
	int32_t   depth;      /* operand stack depth before the instruction, -1 if unreachable */
	int32_t   target;     /* jumps: index of the target instruction */
} chip_insn_t;

int                  chip_syscall_argc(int64_t number);
const char          *chip_syscall_name(int64_t number);

int                  leb128_size(int64_t value);
int                  leb128_encode(uint8_t *out, int64_t value);
bool                 leb128_decode(const uint8_t *in, uint32_t size, uint32_t *pos, int64_t *value);

bool                 chip_decode(const uint8_t *code, uint32_t size, uint32_t addr, chip_insn_t *insn);
bool                 chip_method_decode(chip_program_t *program, uint32_t index, chip_insn_t **insns, uint32_t *count);

/* whether an object of class 'class' is an instance of class 'of' */
static inline bool   chip_is_instance(const chip_program_t *program, uint32_t class, uint32_t of) {
	return class - of <= program->classes[of].last - of;
}

bool                 chip_program_write(const chip_program_t *program, const char *path);
bool                 chip_program_read(chip_program_t *program, const char *path);
void                 chip_program_free(chip_program_t *program);
bool                 chip_program_disasm(chip_program_t *program, FILE *out);

#endif
