/*
	Chip bytecode: instruction set, file format, verifier and disassembler.

	The machine has registers instead of an operand stack, and its
	instructions follow RISC-V: three-register arithmetic, register and
	immediate forms, compare-and-branch without flags, and loads and stores
	as the only instructions that touch objects. Every method has a frame
	of numbered registers, each a 16-byte slot holding an int, a float or
	a reference with a tag byte, so the garbage collector can find the
	references. Register 0 is 'this', the parameters follow, then the
	local variables and the compiler's temporaries.

	An instruction is an opcode byte followed by its operands, each a
	signed LEB128 number (1 to 10 bytes, small values are short), so there
	are no limits on register numbers or immediates. Which operands an
	instruction has is given by its format, a string with one letter per
	operand:

	    d   register written        r   register read
	    i   immediate               l   jump target, a byte offset in the method
	    m   method                  c   class
	    k   string constant         f   field number
	    s   static field            y   syscall number
	    a   array kind (ARRAY_BYTES or ARRAY_SLOTS)
	    b   the first register of a call's arguments: 'this' and the
	        parameters in b, b + 1, ...; the result comes back in b
	    o   the first of the registers that hold an object in the frame
	    t   a jump table: a count n, the default target, then n targets

	A call makes the callee's frame start at register b of the caller's,
	so the arguments become the callee's first registers. The callee's
	frame extends past the caller's, so a call must have its arguments in
	the caller's last live registers: the registers after b are
	overwritten. b is at least 1, so every call moves the frame up and a
	runaway recursion overflows the slot stack. A frame's registers after
	the parameters are undefined when the method is called.

	The verifier (chip_method_decode) checks every method before it runs:
	operands in range, jumps that land on instructions, calls whose
	arguments fit in the frame, registers written before they are read on
	every path, and no path that runs off the end.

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
		           parameter count (including 'this'), register count,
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
#define CHIP_VERSION      4

#define CHIP_MAX_REGS     65535
#define CHIP_MAX_FIELDS   65535
#define CHIP_MAX_CLASSES  65535
#define CHIP_MAX_STATICS  65535
#define CHIP_MAX_OPERANDS 3     /* operands before a jump table */

#define CHIP_NONE         0xffffffffu   /* no parent class, virtual slot or method */

/*
	DEFINE_OP(name, mnemonic, format). Below, d, r1, r2 are the register
	operands in order, i the immediate.

	Integer arithmetic wraps around at 64 bits; dividing by 0 stops the
	program, INT64_MIN / -1 is INT64_MIN with remainder 0, and shifts use
	the low 6 bits of the count. Results of arithmetic and comparisons are
	ints, so 'addi d, r, 0' turns a reference into its address and
	'andi d, r, 255' an int into a char. Comparisons give 1 or 0; the
	other directions swap the operands: a > b is 'slt d, b, a'.
*/
#define CHIP_OPCODES \
	/* constants and moves */ \
	DEFINE_OP(OP_LI,         "li",         "di")    /* d = i; floats are their IEEE 754 bits, null is 0 */ \
	DEFINE_OP(OP_MV,         "mv",         "dr")    /* d = r, with its reference tag */ \
	DEFINE_OP(OP_LDSTR,      "ldstr",      "dk")    /* d = a new char[] with the bytes of constant k */ \
	/* integer arithmetic */ \
	DEFINE_OP(OP_ADD,        "add",        "drr")   /* d = r1 + r2 */ \
	DEFINE_OP(OP_SUB,        "sub",        "drr") \
	DEFINE_OP(OP_MUL,        "mul",        "drr") \
	DEFINE_OP(OP_DIV,        "div",        "drr") \
	DEFINE_OP(OP_REM,        "rem",        "drr") \
	DEFINE_OP(OP_AND,        "and",        "drr") \
	DEFINE_OP(OP_OR,         "or",         "drr") \
	DEFINE_OP(OP_XOR,        "xor",        "drr") \
	DEFINE_OP(OP_SLL,        "sll",        "drr")   /* d = r1 << r2 */ \
	DEFINE_OP(OP_SRA,        "sra",        "drr")   /* d = r1 >> r2, arithmetic */ \
	DEFINE_OP(OP_ADDI,       "addi",       "dri")   /* d = r + i */ \
	DEFINE_OP(OP_ANDI,       "andi",       "dri") \
	DEFINE_OP(OP_ORI,        "ori",        "dri") \
	DEFINE_OP(OP_XORI,       "xori",       "dri")   /* xori d, r, -1 is bitwise not */ \
	DEFINE_OP(OP_SLLI,       "slli",       "dri") \
	DEFINE_OP(OP_SRAI,       "srai",       "dri") \
	DEFINE_OP(OP_NEG,        "neg",        "dr") \
	DEFINE_OP(OP_SEQ,        "seq",        "drr")   /* d = r1 == r2 */ \
	DEFINE_OP(OP_SNE,        "sne",        "drr") \
	DEFINE_OP(OP_SLT,        "slt",        "drr")   /* d = r1 < r2 */ \
	DEFINE_OP(OP_SLE,        "sle",        "drr") \
	/* floats: IEEE 754 doubles */ \
	DEFINE_OP(OP_FADD,       "fadd",       "drr") \
	DEFINE_OP(OP_FSUB,       "fsub",       "drr") \
	DEFINE_OP(OP_FMUL,       "fmul",       "drr") \
	DEFINE_OP(OP_FDIV,       "fdiv",       "drr") \
	DEFINE_OP(OP_FREM,       "frem",       "drr")   /* like C's fmod */ \
	DEFINE_OP(OP_FNEG,       "fneg",       "dr") \
	DEFINE_OP(OP_FEQ,        "feq",        "drr")   /* NaN is unequal to everything, a != b is 'feq' then 'xori 1' */ \
	DEFINE_OP(OP_FLT,        "flt",        "drr") \
	DEFINE_OP(OP_FLE,        "fle",        "drr") \
	DEFINE_OP(OP_I2F,        "i2f",        "dr") \
	DEFINE_OP(OP_F2I,        "f2i",        "dr")    /* truncates, NaN and out of range give INT64_MIN */ \
	/* control */ \
	DEFINE_OP(OP_J,          "j",          "l") \
	DEFINE_OP(OP_BEQ,        "beq",        "rrl")   /* jump if r1 == r2 */ \
	DEFINE_OP(OP_BNE,        "bne",        "rrl") \
	DEFINE_OP(OP_BLT,        "blt",        "rrl") \
	DEFINE_OP(OP_BGE,        "bge",        "rrl") \
	DEFINE_OP(OP_BEQZ,       "beqz",       "rl")    /* jump if r is 0 or null */ \
	DEFINE_OP(OP_BNEZ,       "bnez",       "rl") \
	DEFINE_OP(OP_SWITCH,     "switch",     "rt")    /* jump to target r of the table, the default if there is none */ \
	DEFINE_OP(OP_CALL,       "call",       "bm") \
	DEFINE_OP(OP_CALLVIRT,   "callvirt",   "bm")    /* the method in b's vtable at m's virtual slot */ \
	DEFINE_OP(OP_SYSCALL,    "syscall",    "by") \
	DEFINE_OP(OP_RET,        "ret",        "r") \
	/* objects and arrays */ \
	DEFINE_OP(OP_NEW,        "new",        "dc") \
	DEFINE_OP(OP_NEWLOCAL,   "newlocal",   "dco")   /* d = a new object of class c kept in this frame, from register o on */ \
	DEFINE_OP(OP_GETFIELD,   "getfield",   "drf")   /* d = r.f */ \
	DEFINE_OP(OP_PUTFIELD,   "putfield",   "rrf")   /* r2.f = r1 */ \
	DEFINE_OP(OP_GETSTATIC,  "getstatic",  "ds") \
	DEFINE_OP(OP_PUTSTATIC,  "putstatic",  "rs") \
	DEFINE_OP(OP_NEWARRAY,   "newarray",   "dra")   /* d = a new array of r elements */ \
	DEFINE_OP(OP_ALOAD,      "aload",      "drr")   /* d = r1[r2] */ \
	DEFINE_OP(OP_ASTORE,     "astore",     "rrr")   /* r2[r3] = r1 */ \
	DEFINE_OP(OP_BALOAD,     "baload",     "drr")   /* the same for char[] */ \
	DEFINE_OP(OP_BASTORE,    "bastore",    "rrr") \
	DEFINE_OP(OP_ALEN,       "alen",       "dr") \
	DEFINE_OP(OP_INSTANCEOF, "instanceof", "drc")   /* d = 1 if r is an object of class c or below, else 0 */ \
	DEFINE_OP(OP_CHECKCAST,  "checkcast",  "rc")    /* stops unless r is null or such an object */

#define DEFINE_OP(name, mnemonic, format) name,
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
	An object that newlocal puts in the frame takes 2 registers for its
	header, then one per field.
*/
#define CHIP_LOCAL_HEADER 2

/*
	DEFINE_SYSCALL(number, name, argument count, runtime function). The
	arguments are in registers b, b + 1, ... and the result comes back in
	b. Syscall N is implemented by chip_sys_<function> in runtime.c.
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
	DEFINE_SYSCALL(80, SYS_WINDOW_OPEN, 4, window_open) /* (char[] title, width, height, scale): 1 if a window opened */ \
	DEFINE_SYSCALL(81, SYS_WINDOW_DRAW, 1, window_draw) /* (int[] pixels): show width * height 0xRRGGBB pixels */ \
	DEFINE_SYSCALL(82, SYS_WINDOW_EVENT, 0, window_event) /* next event: key or button code if pressed, -code if released, 0 if none */ \
	DEFINE_SYSCALL(83, SYS_WINDOW_CLOSE, 0, window_close) /* close the window */ \
	DEFINE_SYSCALL(84, SYS_WINDOW_MOUSE, 1, window_mouse) /* (int[] state): pointer x, y and motion dx, dy since the last call */ \
	DEFINE_SYSCALL(85, SYS_WINDOW_GRAB, 1, window_grab) /* (int on): hide the pointer and keep it in the window, 1 if grabbed */ \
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
	const char *format;
} chip_opcode_info_t;

extern const chip_opcode_info_t chip_opcodes[OP_COUNT];

typedef struct chip_method_t {
	char     *name;
	uint32_t  code_offset;
	uint32_t  code_size;
	uint32_t  nparams;      /* including 'this' */
	uint32_t  nregs;        /* registers of the frame, >= nparams */
	uint32_t  vslot;        /* virtual slot, CHIP_NONE if it is never called through a vtable */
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

/*
	A decoded instruction. Its operands are in arg[], in the order of its
	format; for jumps, target is the index of the instruction the label
	operand names. A switch has its targets in table[0 .. ntable), the
	default first.
*/
typedef struct chip_insn_t {
	opcode_t  op;
	int64_t   arg[CHIP_MAX_OPERANDS];
	uint32_t  addr;       /* byte offset in the method */
	uint32_t  size;       /* encoded size in bytes */
	int32_t   target;
	int32_t  *table;
	uint32_t  ntable;
} chip_insn_t;

/* the decoded instructions of a method */
typedef struct chip_code_t {
	chip_insn_t *insns;
	uint32_t     count;
	int32_t     *tables;      /* the switch tables, which insns point into */
} chip_code_t;

/*
	The registers an instruction reads and writes. A call reads its
	arguments, leaves its result in b and overwrites the registers after
	b with the callee's frame.
*/
typedef struct chip_registers_t {
	int64_t   reads[CHIP_MAX_OPERANDS];    /* the 'r' operands */
	int       nreads;
	int64_t   writes[CHIP_MAX_OPERANDS];   /* the 'd' operands, a call's b */
	int       nwrites;
	int64_t   args, nargs;                 /* a call's arguments: registers args .. args + nargs - 1 */
	int64_t   object, nobject;             /* newlocal: the registers of the object */
	int64_t   clobbered;                   /* a call: the registers from here on are overwritten, else -1 */
} chip_registers_t;

void                 chip_insn_registers(const chip_program_t *program, const chip_insn_t *insn, chip_registers_t *use);

int                  chip_syscall_argc(int64_t number);
const char          *chip_syscall_name(int64_t number);

bool                 leb128_decode(const uint8_t *in, uint32_t size, uint32_t *pos, int64_t *value);

bool                 chip_method_decode(chip_program_t *program, uint32_t index, chip_code_t *code);
void                 chip_code_free(chip_code_t *code);

/* whether an object of class 'class' is an instance of class 'of' */
static inline bool   chip_is_instance(const chip_program_t *program, uint32_t class, uint32_t of) {
	return class - of <= program->classes[of].last - of;
}

bool                 chip_program_read(chip_program_t *program, const char *path);
void                 chip_program_free(chip_program_t *program);
bool                 chip_program_disasm(chip_program_t *program, FILE *out);

#endif
