/*
	Runtime support only needed by native executables.

	Generated code does not test for null references, division by zero or
	stack overflow. The hardware does: reading a field of null touches the
	unmapped first page of memory (SIGSEGV), idiv by zero raises SIGFPE and
	running off the slot stack touches its guard region (SIGSEGV). The
	handlers below find the Chip method from the faulting instruction with
	the table chip-native emits and report a normal runtime error.
*/

#define _GNU_SOURCE

#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <ucontext.h>
#include "runtime.h"

/* emitted by chip-native: per method, self-relative offsets of its code and its name */
typedef struct native_method_t {
	int32_t code;
	int32_t name;
} native_method_t;

extern const native_method_t chip_native_methods[];      /* empty unless compiled with -g */
extern const native_method_t chip_native_methods_end[];
extern const char            chip_native_code_start[];
extern const char            chip_native_code_end[];

/* field offsets up to this are covered by the unmapped page at address 0 */
#define NULL_PAGE_LIMIT 4096

static int in_generated_code(uintptr_t pc) {
	return pc >= (uintptr_t)chip_native_code_start && pc < (uintptr_t)chip_native_code_end;
}

/* name of the method containing pc, NULL if unknown */
static const char *method_at(uintptr_t pc) {
	const char *name = NULL;

	for(const native_method_t *m = chip_native_methods; m < chip_native_methods_end; m++) {
		if(pc < (uintptr_t)&m->code + m->code) {
			break;
		}
		name = (const char *)&m->name + m->name;
	}
	return name;
}

static void on_fault(int signal, siginfo_t *info, void *context) {
	ucontext_t *uc      = context;
	greg_t     *regs    = uc->uc_mcontext.gregs;
	uintptr_t   pc      = (uintptr_t)regs[REG_RIP];
	uintptr_t   address = (uintptr_t)info->si_addr;
	const char *method  = method_at(pc);
	int         ours    = in_generated_code(pc);

	if(signal == SIGFPE && ours) {
		/*
			Generated code always divides with idivq %rcx (48 f7 f9). Dividing
			INT64_MIN by -1 overflows and traps too; the language defines the
			result as INT64_MIN remainder 0, so finish the instruction here.
		*/
		const uint8_t *code = (const uint8_t *)pc;
		if(code[0] == 0x48 && code[1] == 0xf7 && code[2] == 0xf9 && regs[REG_RCX] == -1) {
			regs[REG_RDX]  = 0;
			regs[REG_RIP] += 3;
			return;
		}
		chip_rt_panic(RT_ERR_DIVIDE_BY_ZERO, method, -1, 0, 0);
	}
	if(signal == SIGSEGV && address >= (uintptr_t)chip_rt_stack_limit && address < (uintptr_t)chip_rt_guard_end) {
		chip_rt_panic(RT_ERR_STACK_OVERFLOW, method, -1, 0, 0);
	}
	if(signal == SIGSEGV && ours && address < NULL_PAGE_LIMIT) {
		chip_rt_panic(RT_ERR_NULL, method, -1, 0, 0);
	}

	/* a real crash: return and fault again with the default action */
	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_handler = SIG_DFL;
	sigaction(signal, &action, NULL);
}

void chip_rt_init_native(int argc, char **argv) {
	chip_rt_init();
	chip_rt_set_args(argc - 1, argv + 1);

	/*
		The handler can run on the normal stack even for a stack overflow:
		chip_rt_init sizes the slot stack so it fills up before the machine
		stack does.
	*/
	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_sigaction = on_fault;
	action.sa_flags     = SA_SIGINFO;
	sigaction(SIGSEGV, &action, NULL);
	sigaction(SIGFPE, &action, NULL);
}

/*
	Failure paths of generated code: "call chip_rt_bounds_trap" with the
	array in %rax and the index in %rcx, "call chip_rt_cast_trap" with the
	object in %rax, the class it is not in %esi and the class names in
	%rdx. The stack may be unaligned there,
	so the trampolines align it before entering C. The call can be the last
	instruction of a method, so the byte before the return address is the
	one inside it.
*/
__asm__(
	"	.section .text.chip_rt_bounds_trap,\"ax\",@progbits\n"
	"	.globl chip_rt_bounds_trap\n"
	"chip_rt_bounds_trap:\n"
	"	movq (%rsp), %rdx\n"
	"	movq %rcx, %rdi\n"
	"	movq %rax, %rsi\n"
	"	andq $-16, %rsp\n"
	"	call chip_rt_bounds_fail\n"
	"	.section .text.chip_rt_null_trap,\"ax\",@progbits\n"
	"	.globl chip_rt_null_trap\n"
	"chip_rt_null_trap:\n"
	"	movq (%rsp), %rdi\n"
	"	andq $-16, %rsp\n"
	"	call chip_rt_null_fail\n"
	"	.section .text.chip_rt_cast_trap,\"ax\",@progbits\n"
	"	.globl chip_rt_cast_trap\n"
	"chip_rt_cast_trap:\n"
	"	movq (%rsp), %rcx\n"
	"	movq %rax, %rdi\n"
	"	andq $-16, %rsp\n"
	"	call chip_rt_cast_fail\n"
	"	.text\n"
);

_Noreturn void chip_rt_bounds_fail(int64_t index, object_t *array, uintptr_t ret) {
	chip_rt_panic(RT_ERR_BOUNDS, method_at(ret - 1), -1, index, array->count);
}

_Noreturn void chip_rt_null_fail(uintptr_t ret) {
	chip_rt_panic(RT_ERR_NULL, method_at(ret - 1), -1, 0, 0);
}

_Noreturn void chip_rt_cast_fail(object_t *object, uint32_t class, const char *const *names, uintptr_t ret) {
	const char *from = object->kind == RT_KIND_OBJECT ? names[object->class] : "an array";
	chip_rt_fail(method_at(ret - 1), -1, "cannot cast %s to %s", from, names[class]);
}

/* string constants in native code are a 32-bit length followed by the bytes */
void chip_rt_ldc(const uint32_t *constant, slot_t *dest) {
	chip_rt_string((const char *)(constant + 1), *constant, dest);
}
