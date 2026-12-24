#ifndef GEN_H
#define GEN_H

#include "parse.h"
#include <stdint.h>
#include <arpa/inet.h>

#define LIST_OF_OPS \
	DEFINE_OP(OP_NOP, "nop", false) \
	DEFINE_OP(OP_LOAD, "load", true) \
	DEFINE_OP(OP_LOAD_0, "load_0", false) \
	DEFINE_OP(OP_LOAD_1, "load_1", false) \
	DEFINE_OP(OP_LOAD_2, "load_2", false) \
	DEFINE_OP(OP_LOAD_3, "load_3", false) \
	DEFINE_OP(OP_LOAD_4, "load_4", false) \
	DEFINE_OP(OP_LOAD_5, "load_5", false) \
	DEFINE_OP(OP_STORE, "store", true) \
	DEFINE_OP(OP_STORE_0, "store_0", false) \
	DEFINE_OP(OP_STORE_1, "store_1", false) \
	DEFINE_OP(OP_STORE_2, "store_2", false) \
	DEFINE_OP(OP_STORE_3, "store_3", false) \
	DEFINE_OP(OP_STORE_4, "store_4", false) \
	DEFINE_OP(OP_STORE_5, "store_5", false) \
	DEFINE_OP(OP_PUSH,  "push", true) \
	DEFINE_OP(OP_PUSH_0,  "push_0", false) \
	DEFINE_OP(OP_PUSH_1,  "push_1", false) \
	DEFINE_OP(OP_PUSH_2,  "push_2", false) \
	DEFINE_OP(OP_PUSH_3,  "push_3", false) \
	DEFINE_OP(OP_PUSH_4,  "push_4", false) \
	DEFINE_OP(OP_PUSH_5,  "push_5", false) \
	DEFINE_OP(OP_POP, "pop", false) \
	DEFINE_OP(OP_CMPEQ, "cmpeq", false) \
	DEFINE_OP(OP_CMPGT, "cmpgt", false) \
	DEFINE_OP(OP_CMPLT, "cmplt", false) \
	DEFINE_OP(OP_SHR, "shr", false) \
	DEFINE_OP(OP_SHL, "shl", false) \
	DEFINE_OP(OP_ADD, "add", false) \
	DEFINE_OP(OP_SUB, "sub", false) \
	DEFINE_OP(OP_MUL, "mul", false) \
	DEFINE_OP(OP_DIV, "div", false) \
	DEFINE_OP(OP_NEG, "neg", false) \
	DEFINE_OP(OP_MOD, "mod", false) \
	DEFINE_OP(OP_NOT, "not", false) \
	DEFINE_OP(OP_OR, "or", false) \
	DEFINE_OP(OP_XOR, "xor", false) \
	DEFINE_OP(OP_AND, "and", false) \
	DEFINE_OP(OP_FADD, "fadd", false) \
	DEFINE_OP(OP_FSUB, "fsub", false) \
	DEFINE_OP(OP_FMUL, "fmul", false) \
	DEFINE_OP(OP_FDIV, "fdiv", false) \
	DEFINE_OP(OP_FNEG, "fneg", false) \
	DEFINE_OP(OP_FMOD, "fmod", false) \
	DEFINE_OP(OP_I2F, "i2f", false) \
	DEFINE_OP(OP_DUP, "dup", false) \
	DEFINE_OP(OP_LOAD_CONST, "loadconst", true) \
	DEFINE_OP(OP_LOAD_FIELD, "loadfield", true) \
	DEFINE_OP(OP_STORE_FIELD, "storefield", true) \
	DEFINE_OP(OP_CALL, "call", true) \
	DEFINE_OP(OP_SYSCALL, "syscall", false) \
	DEFINE_OP(OP_ALLOC, "alloc", true) \
	DEFINE_OP(OP_NEW_ARRAY, "newarr", true) \
	DEFINE_OP(OP_LOAD_ARRAY, "loadarr", false) \
	DEFINE_OP(OP_STORE_ARRAY, "storearr", false) \
	DEFINE_OP(OP_JE, "je", true) \
	DEFINE_OP(OP_JMP, "jmp", true) \
	DEFINE_OP(OP_RET, "ret", false) \
	DEFINE_OP(OP_HALT, "halt", false)

/* ops */
#define DEFINE_OP(name, display, left) name,
typedef enum {
	LIST_OF_OPS
} op_type_t;
#undef DEFINE_OP

/* mnemonic names for ops */
#define DEFINE_OP(name, display, left) display,
static char *op_display[] = {
	LIST_OF_OPS
};
#undef DEFINE_OP

/* ops that has a left oprand */
#define DEFINE_OP(name, display, left) left,
static bool op_size[] = {
	LIST_OF_OPS
};
#undef DEFINE_OP

typedef struct constant_t {
	list_node_t node;
	char *data;
	bool obfuscated;
} constant_t;

typedef struct label_t {
	ty_method_t *method;
	char name[256];
	int line;
} label_t;

typedef struct op_t {
	op_type_t op;
	uint64_t left;
	char *label;
	int width;
} op_t;

typedef struct __attribute__((__packed__)) chip_hdr_t {
	char magic[8];
	uint32_t version;
	uint64_t code_size;
	uint64_t const_size;
	uint64_t entry;
} chip_hdr_t;

static int        rand_string();

void              emit_label_to_address();
label_t             emit_get_label(const char *name);
label_t             emit_label(const char *name);
static op_t        *emit_op(op_type_t op);
static op_t        *emit_op_left(op_type_t op, uint64_t left);
static op_t        *emit_op_left_label(op_type_t op, const char *left);
static int        emit_constant(list_t *list, char *data, bool obfuscated);
static void       emit_file(const char *file);

uint8_t           closest_container_size(int64_t number);

static void       gen_program(node_t *node);
static void       gen_import(node_t *node);
static void       gen_class(node_t *node);
static int        gen_param(node_t *node);
static int        gen_arg(node_t *node);
static void       gen_method(node_t *node);
static void       gen_if(node_t *node);
static void       gen_while(node_t *node);
static void       gen_for(node_t *node);
static void       gen_block(node_t *node);
static void       gen_variable(node_t *node);
static void       gen_member(node_t *node);
static void       gen_new(node_t *node);
static void       gen_new_array(node_t *node);
static void       gen_array_member(node_t *node);
static void       gen_expr(node_t *node);
static void       gen_neg(node_t *node);
static void       gen_bitnot(node_t *node);
static void       gen_not(node_t *node);
static void       gen_cast(node_t *node);
static void       gen_decl(node_t *node);
static void       gen_assign(node_t *node);
static void       gen_store(node_t *node);
static void       gen_binary(node_t *node);
static void       gen_char(node_t *node);
static void       gen_number(node_t *node);
static void       gen_float(node_t *node);
static void       gen_string(node_t *node);
static void       gen_return(node_t *node);
static void       gen_call(node_t *node);
static void       gen_syscall(node_t *node);
static void       gen_visitor(node_t *node);
void              gen(node_t *node, const char *file);

#endif