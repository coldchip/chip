/*
	Chip runtime: object model, garbage collector and syscalls.
	See runtime.h for the memory layout.
*/

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <limits.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include "runtime.h"

#define GC_MIN_THRESHOLD   (8u << 20)
#define STACK_MAX_SLOTS    (1u << 22)
#define C_STACK_MARGIN     (1u << 20)

slot_t          *chip_rt_stack_base    = NULL;
slot_t          *chip_rt_stack_limit   = NULL;
slot_t          *chip_rt_stack_top     = NULL;
char            *chip_rt_guard_end     = NULL;

static object_t *objects         = NULL;
static size_t    allocated_bytes = 0;     /* bytes allocated since the last collection */
static size_t    gc_threshold    = GC_MIN_THRESHOLD;

static slot_t         *statics      = NULL;
static int64_t         nstatics     = 0;

static int             program_argc = 0;
static char          **program_argv = NULL;

static struct timespec clock_start;      /* tv_sec 0: not started */
static uint64_t        random_state = 0;   /* 0: not seeded yet */

/*
	Every runtime error goes through chip_rt_fail(). Each libc function the runtime
	uses costs native executables a few dozen bytes of linking tables, so
	errors are written with vdprintf alone, straight to file descriptor 2.
*/
static void print_error(const char *format, ...) {
	va_list args;
	va_start(args, format);
	vdprintf(STDERR_FILENO, format, args);
	va_end(args);
}

_Noreturn void chip_rt_fail(const char *method, int64_t addr, const char *format, ...) {
	va_list args;

	fflush(stdout);
	print_error("runtime error: ");
	va_start(args, format);
	vdprintf(STDERR_FILENO, format, args);
	va_end(args);

	if(method) {
		print_error(addr >= 0 ? "\n    in %s at bytecode offset %04llx" : "\n    in %s", method, (long long)addr);
	}
	print_error("\n");
	exit(1);
}

#define fatal(...) chip_rt_fail(NULL, -1, __VA_ARGS__)

_Noreturn void chip_rt_panic(int error, const char *method, int64_t addr, int64_t a, int64_t b) {
	static const char *messages[] = {
		[RT_ERR_NULL]           = "null reference",
		[RT_ERR_BOUNDS]         = "index %lld out of bounds for length %lld",
		[RT_ERR_DIVIDE_BY_ZERO] = "division by zero",
		[RT_ERR_ARRAY_KIND]     = "value has the wrong kind of object",
		[RT_ERR_NEGATIVE_SIZE]  = "negative array size %lld",
		[RT_ERR_STACK_OVERFLOW] = "stack overflow",
	};

	chip_rt_fail(method, addr, messages[error], (long long)a, (long long)b);
}

void chip_rt_set_statics(slot_t *slots, int64_t count) {
	statics  = slots;
	nstatics = count;
}

void chip_rt_set_args(int argc, char **argv) {
	program_argc = argc;
	program_argv = argv;
}

void chip_rt_init(void) {
	struct sigaction ignore;
	memset(&ignore, 0, sizeof(ignore));
	ignore.sa_handler = SIG_IGN;
	sigaction(SIGPIPE, &ignore, NULL);

	/*
		Native code keeps one 16-byte return record per call on the machine
		stack and at least one slot per call on the slot stack, so a slot
		stack no larger than the machine stack overflows first.
	*/
	struct rlimit limit;
	size_t        machine = 8u << 20;
	if(getrlimit(RLIMIT_STACK, &limit) == 0 && limit.rlim_cur != RLIM_INFINITY) {
		machine = (size_t)limit.rlim_cur;
	}
	size_t slots = machine > 2 * C_STACK_MARGIN ? (machine - C_STACK_MARGIN) / sizeof(slot_t) : machine / 2 / sizeof(slot_t);
	if(slots > STACK_MAX_SLOTS) {
		slots = STACK_MAX_SLOTS;
	}

	/*
		Behind the stack is a guard region at least as large as the biggest
		possible frame, so native code that runs past the end touches the
		guard and faults instead of corrupting memory. Pages are committed
		only when the program touches them.
	*/
	/*
		A frame can start inside the last frame-sized stretch, so the guard
		covers two frames. The whole range is reserved inaccessible, then
		the stack itself is mapped over its start. x86-64 pages are 4 KiB.
	*/
	size_t page  = 4096;
	size_t size  = (slots * sizeof(slot_t) + page - 1) / page * page;
	size_t guard = (2 * (size_t)(CHIP_MAX_REGS + 1) * sizeof(slot_t) + page - 1) / page * page;

	char *stack = mmap(NULL, size + guard, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if(stack == MAP_FAILED ||
	   mmap(stack, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED) {
		fatal("out of memory");
	}

	chip_rt_stack_base  = (slot_t *)stack;
	chip_rt_stack_limit = (slot_t *)(stack + size);
	chip_rt_stack_top   = chip_rt_stack_base;
	chip_rt_guard_end   = stack + size + guard;
}

/*
	allocation

	Most objects are small: strings, short arrays, objects with a few
	fields. Those, up to SMALL_LIMIT bytes, come from a free list per size
	in steps of SMALL_STEP bytes, and new ones are cut from chunks of
	CHUNK_SIZE bytes; the collector puts freed ones back on their list.
	That is a few instructions instead of calloc and free, which glibc
	spends most of its time on for small blocks. Bigger objects come from
	calloc.
*/

#define SMALL_STEP  16
#define SMALL_LIMIT 512
#define CHUNK_SIZE  (256u << 10)

typedef struct free_block_t {
	struct free_block_t *next;
} free_block_t;

static free_block_t *free_lists[SMALL_LIMIT / SMALL_STEP + 1];
static char         *chunk_next = NULL;
static char         *chunk_end  = NULL;

/* the bytes an object takes, rounded up to SMALL_STEP for small ones */
static size_t object_size(object_kind_t kind, int64_t count) {
	size_t size = sizeof(object_t) + (kind == RT_KIND_BYTES ? (size_t)count + 1 : (size_t)count * sizeof(slot_t));
	return size <= SMALL_LIMIT ? (size + SMALL_STEP - 1) / SMALL_STEP * SMALL_STEP : size;
}

/* zeroed memory for a small object, NULL if there is none */
static void *small_allocate(size_t size) {
	free_block_t **list = &free_lists[size / SMALL_STEP];
	if(*list) {
		free_block_t *block = *list;
		*list = block->next;
		memset(block, 0, size);
		return block;
	}
	if((size_t)(chunk_end - chunk_next) < size) {
		chunk_next = calloc(1, CHUNK_SIZE);
		if(!chunk_next) {
			chunk_end = NULL;
			return NULL;
		}
		chunk_end = chunk_next + CHUNK_SIZE;
	}
	void *block = chunk_next;
	chunk_next += size;
	return block;
}

static void release(object_t *object) {
	size_t size = object_size(object->kind, object->count);
	if(size > SMALL_LIMIT) {
		free(object);
		return;
	}
	free_block_t *block = (free_block_t *)object;
	block->next = free_lists[size / SMALL_STEP];
	free_lists[size / SMALL_STEP] = block;
}

static object_t *allocate(object_kind_t kind, uint32_t class, int64_t count) {
	size_t size = object_size(kind, count);

	if(allocated_bytes + size > gc_threshold) {
		chip_rt_gc();
	}

	object_t *object = size <= SMALL_LIMIT ? small_allocate(size) : calloc(1, size);
	if(!object) {
		chip_rt_gc();
		object = size <= SMALL_LIMIT ? small_allocate(size) : calloc(1, size);
		if(!object) {
			fatal("out of memory");
		}
	}

	object->next  = objects;
	object->count = count;
	object->kind  = kind;
	object->class = class;
	objects       = object;

	allocated_bytes += size;

	return object;
}

static void set_ref(slot_t *slot, object_t *object) {
	slot->ref    = object;
	slot->is_ref = 1;
}

void chip_rt_new(int64_t nfields, int64_t class, slot_t *dest) {
	set_ref(dest, allocate(RT_KIND_OBJECT, (uint32_t)class, nfields));
}

static object_t *new_array(int64_t count, int64_t kind) {
	if(count < 0) {
		fatal("negative array size %lld", (long long)count);
	}
	if(count > (INT64_C(1) << 36)) {
		fatal("array of %lld elements is too large", (long long)count);
	}

	/* char[] has one extra zero byte, so the contents can be handed to C as a string */
	return allocate(kind == ARRAY_BYTES ? RT_KIND_BYTES : RT_KIND_SLOTS, CHIP_NONE, count);
}

void chip_rt_newarray(int64_t length, int64_t kind, slot_t *dest) {
	set_ref(dest, new_array(length, kind));
}

void chip_rt_string(const char *data, int64_t length, slot_t *dest) {
	object_t *object = new_array(length, ARRAY_BYTES);
	memmove(object->slots, data, (size_t)length);
	set_ref(dest, object);
}

/*
	mark & sweep garbage collector

	The roots are the static fields and the slots in [stack base, stack
	top): every frame's registers. Marking uses an explicit stack so long
	linked lists can not overflow the C stack.
*/

static object_t **mark_stack          = NULL;
static size_t     mark_stack_size     = 0;
static size_t     mark_stack_capacity = 0;

static void mark_push(object_t *object) {
	if(object->marked) {
		return;
	}
	object->marked = 1;

	if(object->kind == RT_KIND_BYTES) {
		return;
	}

	if(mark_stack_size == mark_stack_capacity) {
		mark_stack_capacity = mark_stack_capacity ? mark_stack_capacity * 2 : 1024;
		mark_stack = realloc(mark_stack, mark_stack_capacity * sizeof(object_t *));
		if(!mark_stack) {
			fatal("out of memory");
		}
	}
	mark_stack[mark_stack_size++] = object;
}

static void mark_slots(slot_t *begin, slot_t *end) {
	for(slot_t *slot = begin; slot < end; slot++) {
		if(slot->is_ref && slot->ref) {
			mark_push(slot->ref);
		}
	}
}

void chip_rt_gc(void) {
	mark_slots(statics, statics + nstatics);
	mark_slots(chip_rt_stack_base, chip_rt_stack_top);

	while(mark_stack_size > 0) {
		object_t *object = mark_stack[--mark_stack_size];
		mark_slots(object->slots, object->slots + object->count);
	}

	object_t **link       = &objects;
	size_t     live_bytes = 0;

	while(*link) {
		object_t *object = *link;
		if(object->marked) {
			object->marked = 0;
			live_bytes += object_size(object->kind, object->count);
			link = &object->next;
		} else {
			*link = object->next;
			release(object);
		}
	}

	allocated_bytes = live_bytes;
	gc_threshold    = live_bytes * 2 > GC_MIN_THRESHOLD ? live_bytes * 2 : GC_MIN_THRESHOLD;
}

/*
	syscalls
*/

static object_t *arg_bytes(slot_t *args, int index, const char *name) {
	slot_t *arg = &args[index];
	if(!arg->is_ref || !arg->ref) {
		fatal("%s: argument %d is null", name, index + 1);
	}
	if(arg->ref->kind != RT_KIND_BYTES) {
		fatal("%s: argument %d is not a char[]", name, index + 1);
	}
	return arg->ref;
}

static void check_range(object_t *array, int64_t offset, int64_t length, const char *name) {
	if(offset < 0 || length < 0 || offset > array->count || length > array->count - offset) {
		fatal("%s: range %lld+%lld is out of bounds for length %lld", name,
			(long long)offset, (long long)length, (long long)array->count);
	}
}

static void result(slot_t *args, int64_t value) {
	args[0].i      = value;
	args[0].is_ref = 0;
}

void chip_sys_print_int(slot_t *args) {
	fprintf(stdout, "%lld\n", (long long)args[0].i);
	result(args, 0);
}

void chip_sys_putchar(slot_t *args) {
	char c = (char)args[0].i;
	fwrite(&c, 1, 1, stdout);
	result(args, 0);
}

void chip_sys_print(slot_t *args) {
	object_t *s = arg_bytes(args, 0, "print");
	check_range(s, args[1].i, args[2].i, "print");
	fwrite((char *)s->slots + args[1].i, 1, (size_t)args[2].i, stdout);
	result(args, 0);
}

void chip_sys_clock_start(slot_t *args) {
	clock_gettime(CLOCK_MONOTONIC, &clock_start);
	result(args, 0);
}

/* seconds since clock_start, which starts the clock if it never ran */
void chip_sys_nano_time(slot_t *args) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	result(args, (int64_t)now.tv_sec * 1000000000 + now.tv_nsec);
}

void chip_sys_sleep(slot_t *args) {
	int64_t milliseconds = args[0].i;
	if(milliseconds > 0) {
		struct timespec delay = { (time_t)(milliseconds / 1000), (long)(milliseconds % 1000) * 1000000 };
		while(nanosleep(&delay, &delay) != 0) {
		}
	}
	result(args, 0);
}

void chip_sys_clock_elapsed(slot_t *args) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	if(clock_start.tv_sec == 0 && clock_start.tv_nsec == 0) {
		clock_start = now;
	}
	args[0].f      = (double)(now.tv_sec - clock_start.tv_sec) + (double)(now.tv_nsec - clock_start.tv_nsec) / 1e9;
	args[0].is_ref = 0;
}

/* xorshift64*, the same sequence on every platform for a given CHIP_RANDOM_SEED */
void chip_sys_rand(slot_t *args) {
	if(random_state == 0) {
		struct timespec now;
		clock_gettime(CLOCK_REALTIME, &now);
		const char *seed = getenv("CHIP_RANDOM_SEED");
		uint64_t    mix  = seed ? strtoull(seed, NULL, 10) : (uint64_t)now.tv_sec ^ (uint64_t)now.tv_nsec;
		random_state = 0x9e3779b97f4a7c15ull ^ (mix * 0xbf58476d1ce4e5b9ull);
		if(random_state == 0) {
			random_state = 1;
		}
	}
	random_state ^= random_state >> 12;
	random_state ^= random_state << 25;
	random_state ^= random_state >> 27;
	result(args, (int64_t)((random_state * 0x2545f4914f6cdd1dull) >> 33));
}

void chip_sys_socket(slot_t *args) {
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if(fd >= 0) {
		setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &(int){1}, sizeof(int));
	}
	result(args, fd);
}

void chip_sys_bind(slot_t *args) {
	object_t *ip      = arg_bytes(args, 1, "bind");
	char     *address = strndup((char *)ip->slots, (size_t)ip->count);

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family      = AF_INET;
	addr.sin_addr.s_addr = inet_addr(address);
	addr.sin_port        = htons((uint16_t)args[2].i);
	free(address);

	int fd = (int)args[0].i;
	result(args, bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(fd, 16) == 0);
}

void chip_sys_accept(slot_t *args) {
	result(args, accept((int)args[0].i, NULL, NULL));
}

void chip_sys_read(slot_t *args) {
	object_t *buffer = arg_bytes(args, 1, "read");
	check_range(buffer, 0, args[2].i, "read");
	result(args, read((int)args[0].i, buffer->slots, (size_t)args[2].i));
}

void chip_sys_write(slot_t *args) {
	object_t *buffer = arg_bytes(args, 1, "write");
	check_range(buffer, 0, args[2].i, "write");
	result(args, write((int)args[0].i, buffer->slots, (size_t)args[2].i));
}

void chip_sys_close(slot_t *args) {
	result(args, close((int)args[0].i));
}

void chip_sys_exit(slot_t *args) {
	exit((int)args[0].i);
}

void chip_sys_array_copy(slot_t *args) {
	slot_t *d = &args[0];
	slot_t *s = &args[2];
	if(!d->is_ref || !d->ref || !s->is_ref || !s->ref) {
		fatal("array_copy: array is null");
	}
	if(d->ref->kind != s->ref->kind || d->ref->kind == RT_KIND_OBJECT) {
		fatal("array_copy: arrays have different element types");
	}
	int64_t length = args[4].i;
	check_range(d->ref, args[1].i, length, "array_copy");
	check_range(s->ref, args[3].i, length, "array_copy");

	size_t element = d->ref->kind == RT_KIND_BYTES ? 1 : sizeof(slot_t);
	memmove((char *)d->ref->slots + args[1].i * element, (char *)s->ref->slots + args[3].i * element, (size_t)length * element);
	result(args, 0);
}

void chip_sys_gc(slot_t *args) {
	chip_rt_gc();
	result(args, 0);
}

void chip_sys_read_line(slot_t *args) {
	object_t *buffer = arg_bytes(args, 0, "read_line");
	int64_t   size   = args[1].i;
	check_range(buffer, 0, size, "read_line");

	fflush(stdout);

	int64_t length = 0;
	int     c      = EOF;
	while(length < size && (c = getchar()) != EOF && c != '\n') {
		((char *)buffer->slots)[length++] = (char)c;
	}
	result(args, (length == 0 && c == EOF) ? -1 : length);
}

void chip_sys_float_to_string(slot_t *args) {
	object_t *buffer = arg_bytes(args, 1, "float_to_string");
	int       length = snprintf((char *)buffer->slots, (size_t)buffer->count + 1, "%f", args[0].f);
	result(args, length > buffer->count ? buffer->count : length);
}

/* a char[] argument as a C string; char[] objects always have a zero byte after their elements */
static const char *arg_string(slot_t *args, int index, const char *name) {
	return (const char *)arg_bytes(args, index, name)->slots;
}

/* the result is a new char[] holding text, or null */
static void result_string(slot_t *args, const char *text) {
	if(!text) {
		args[0].ref    = NULL;
		args[0].is_ref = 0;
		return;
	}
	chip_rt_string(text, (int64_t)strlen(text), &args[0]);
}

void chip_sys_open(slot_t *args) {
	static const int modes[] = { O_RDONLY, O_WRONLY | O_CREAT | O_TRUNC, O_WRONLY | O_CREAT | O_APPEND };
	const char *path = arg_string(args, 0, "open");
	int64_t     mode = args[1].i;
	result(args, mode >= 0 && mode <= 2 ? open(path, modes[mode] | O_CLOEXEC, 0644) : -1);
}

void chip_sys_argc(slot_t *args) {
	result(args, program_argc);
}

void chip_sys_arg(slot_t *args) {
	int64_t i = args[0].i;
	if(i < 0 || i >= program_argc) {
		fatal("arg: index %lld out of bounds for %d arguments", (long long)i, program_argc);
	}
	result_string(args, program_argv[i]);
}

void chip_sys_getenv(slot_t *args) {
	result_string(args, getenv(arg_string(args, 0, "getenv")));
}

void chip_sys_realpath(slot_t *args) {
	char resolved[PATH_MAX];
	result_string(args, realpath(arg_string(args, 0, "realpath"), resolved));
}

void chip_sys_parse_float(slot_t *args) {
	args[0].f      = strtod(arg_string(args, 0, "parse_float"), NULL);
	args[0].is_ref = 0;
}

void chip_sys_panic(slot_t *args) {
	object_t *message = arg_bytes(args, 0, "panic");
	fatal("%.*s", (int)message->count, (const char *)message->slots);
}
