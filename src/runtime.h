/*
	Chip runtime: object model, garbage collector and syscalls.

	Shared by the bytecode interpreter (chip run) and by native executables
	produced by chip-native, which link it in as libchiprt.a. Every function
	is in its own section, so a native executable only contains the parts
	it calls.

	All live values sit in one array of slots, the slot stack. A frame is a
	window into it: the registers of a method, 'this' and the parameters
	first. A call passes arguments by making the callee's frame start at the
	first argument, and the return value replaces it.

	The garbage collector's roots are the static fields and the slots below
	chip_rt_stack_top, the highest end of a frame so far, which every method
	raises when it starts. So a slot is scanned by every collection from
	the moment it is first written, and never refers to a freed object, even
	when it is a dead register: a frame's registers do not have to be
	cleared, and the registers of a caller above a smaller callee's frame
	stay roots.
*/

#ifndef RUNTIME_H
#define RUNTIME_H

#include <stddef.h>
#include <stdint.h>
#include "bytecode.h"

typedef struct object_t object_t;

/* a register, field, array element or static field */
typedef struct slot_t {
	union {
		int64_t   i;
		double    f;
		object_t *ref;
	};
	uint8_t   is_ref;     /* 1 if ref is a reference (or null) the collector follows */
	uint8_t   unused[7];
} slot_t;

typedef enum {
	RT_KIND_OBJECT = 0,  /* class instance, 'count' fields */
	RT_KIND_BYTES  = 1,  /* char[], 'count' bytes */
	RT_KIND_SLOTS  = 2   /* any other array, 'count' slots */
} object_kind_t;

struct object_t {
	object_t *next;      /* list of every object, walked by the sweep */
	int64_t   count;     /* number of fields or elements */
	uint16_t  kind;
	uint16_t  marked;
	uint32_t  class;     /* RT_KIND_OBJECT: index in the class table, CHIP_NONE for arrays */
	slot_t    slots[];   /* fields or elements; char[] stores bytes here */
};

/* layout used by generated native code */
#define RT_SLOT_SIZE        16
#define RT_SLOT_TAG         8
#define RT_OBJ_COUNT        8
#define RT_OBJ_KIND         16
#define RT_OBJ_CLASS        20
#define RT_OBJ_DATA         24

_Static_assert(sizeof(slot_t) == RT_SLOT_SIZE, "slot layout");
_Static_assert(offsetof(slot_t, is_ref) == RT_SLOT_TAG, "slot layout");
_Static_assert(offsetof(object_t, count) == RT_OBJ_COUNT, "object layout");
_Static_assert(offsetof(object_t, kind) == RT_OBJ_KIND, "object layout");
_Static_assert(offsetof(object_t, class) == RT_OBJ_CLASS, "object layout");
_Static_assert(offsetof(object_t, slots) == RT_OBJ_DATA, "object layout");

typedef enum {
	RT_ERR_NULL,
	RT_ERR_BOUNDS,
	RT_ERR_DIVIDE_BY_ZERO,
	RT_ERR_ARRAY_KIND,
	RT_ERR_NEGATIVE_SIZE,
	RT_ERR_STACK_OVERFLOW
} rt_error_t;

extern slot_t       *chip_rt_stack_base;
extern slot_t       *chip_rt_stack_limit;   /* first slot past the end, the guard region starts here */
extern slot_t       *chip_rt_stack_top;     /* the end of the slots frames have used, see above */
extern char         *chip_rt_guard_end;

void                 chip_rt_init(void);
void                 chip_rt_set_args(int argc, char **argv);   /* the program's arguments, for SYS_ARGC and SYS_ARG */
void                 chip_rt_set_statics(slot_t *statics, int64_t count);   /* static fields, roots for the garbage collector */

/*
	Native executables (runtime_native.c): chip_rt_init plus signal
	handlers that turn faults in generated code into runtime errors.
*/
void                 chip_rt_init_native(int argc, char **argv);
_Noreturn void       chip_rt_bounds_fail(int64_t index, object_t *array, uintptr_t return_address);
_Noreturn void       chip_rt_null_fail(uintptr_t return_address);
_Noreturn void       chip_rt_cast_fail(object_t *object, uint32_t class, const char *const *class_names, uintptr_t return_address);
void                 chip_rt_ldc(const uint32_t *constant, slot_t *dest);

/* allocation writes the new reference to dest, which can be one of the roots */
void                 chip_rt_new(int64_t nfields, int64_t class, slot_t *dest);
void                 chip_rt_newarray(int64_t length, int64_t kind, slot_t *dest);
void                 chip_rt_string(const char *data, int64_t length, slot_t *dest);
void                 chip_rt_gc(void);

double               chip_rt_fmod(double a, double b);
int64_t              chip_rt_f2i(double value);

/* prints "runtime error: ..." and exits; addr < 0 leaves out the bytecode offset */
_Noreturn void       chip_rt_panic(int error, const char *method, int64_t addr, int64_t a, int64_t b);
_Noreturn void       chip_rt_fail(const char *method, int64_t addr, const char *format, ...) __attribute__((format(printf, 3, 4)));

/*
	Syscalls (CHIP_SYSCALLS in bytecode.h): the arguments are args[0..argc),
	the result is written to args[0].
*/
#define DEFINE_SYSCALL(number, name, argc, function) void chip_sys_##function(slot_t *args);
CHIP_SYSCALLS
#undef DEFINE_SYSCALL

#endif
