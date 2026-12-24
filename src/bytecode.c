/*
	Chip bytecode: encoding, file format, verifier and disassembler.
	See bytecode.h for the description of the format.
*/

#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include "bytecode.h"

#define DEFINE_OP(name, mnemonic, operand, pops, pushes) [name] = { mnemonic, operand, pops, pushes },
const chip_opcode_info_t chip_opcodes[OP_COUNT] = {
	CHIP_OPCODES
};
#undef DEFINE_OP

int chip_syscall_argc(int64_t number) {
	switch(number) {
#define DEFINE_SYSCALL(number, name, argc, function) case number: return argc;
		CHIP_SYSCALLS
#undef DEFINE_SYSCALL
	}
	return -1;
}

const char *chip_syscall_name(int64_t number) {
	switch(number) {
#define DEFINE_SYSCALL(number, name, argc, function) case number: return #name;
		CHIP_SYSCALLS
#undef DEFINE_SYSCALL
	}
	return "SYS_UNKNOWN";
}

/*
	signed LEB128: 7 bits per byte, least significant group first, the high
	bit says another byte follows. Bit 6 of the last byte is the sign.
*/

int leb128_encode(uint8_t *out, int64_t value) {
	int n = 0;
	for(;;) {
		uint8_t byte = value & 0x7f;
		/* arithmetic shift right by 7, written without relying on >> of negatives */
		value = value < 0 ? ~(~value >> 7) : value >> 7;

		bool done = (value == 0 && !(byte & 0x40)) || (value == -1 && (byte & 0x40));
		out[n++] = done ? byte : (byte | 0x80);
		if(done) {
			return n;
		}
	}
}

int leb128_size(int64_t value) {
	uint8_t buf[10];
	return leb128_encode(buf, value);
}

bool leb128_decode(const uint8_t *in, uint32_t size, uint32_t *pos, int64_t *value) {
	uint64_t result = 0;
	int      shift  = 0;
	uint8_t  byte;

	do {
		if(*pos >= size || shift >= 64) {
			return false;
		}
		byte = in[(*pos)++];
		result |= (uint64_t)(byte & 0x7f) << shift;
		shift += 7;
	} while(byte & 0x80);

	if(shift < 64 && (byte & 0x40)) {
		result |= ~(uint64_t)0 << shift;
	}

	*value = (int64_t)result;
	return true;
}

bool chip_decode(const uint8_t *code, uint32_t size, uint32_t addr, chip_insn_t *insn) {
	uint32_t pos = addr;

	if(pos >= size || code[pos] >= OP_COUNT) {
		return false;
	}

	insn->op      = (opcode_t)code[pos++];
	insn->operand = 0;
	insn->addr    = addr;
	insn->depth   = -1;
	insn->target  = -1;

	if(chip_opcodes[insn->op].has_operand && !leb128_decode(code, size, &pos, &insn->operand)) {
		return false;
	}

	insn->size = pos - addr;
	return true;
}

static bool verify_error(const chip_program_t *program, uint32_t index, uint32_t addr, const char *message) {
	fprintf(stderr, "bytecode error in %s at %04x: %s\n", program->methods[index].name, addr, message);
	return false;
}

/* number of stack slots an instruction pops */
static int insn_pops(const chip_program_t *program, const chip_insn_t *insn) {
	switch(insn->op) {
		case OP_CALL:
		case OP_CALLVIRT: return (int)program->methods[insn->operand].nparams;
		case OP_SYSCALL: return chip_syscall_argc(insn->operand);
		default:         return chip_opcodes[insn->op].pops;
	}
}

/*
	Decode one method and verify it: every operand is in range, every jump
	lands on an instruction, nothing falls off the end, and the stack depth
	is the same on every path into an instruction. On success *insns holds
	the decoded instructions (caller frees) with their depth and jump target.
*/
bool chip_method_decode(chip_program_t *program, uint32_t index, chip_insn_t **insns_out, uint32_t *count_out) {
	chip_method_t *method = &program->methods[index];
	const uint8_t *code   = program->code + method->code_offset;
	uint32_t       size   = method->code_size;

	chip_insn_t *insns    = malloc(sizeof(chip_insn_t) * (size + 1));
	int32_t     *at_addr  = malloc(sizeof(int32_t) * (size + 1));
	uint32_t    *worklist = malloc(sizeof(uint32_t) * (size + 1));
	uint32_t     count    = 0;
	bool         ok       = false;

	for(uint32_t i = 0; i <= size; i++) {
		at_addr[i] = -1;
	}

	if(size == 0) {
		verify_error(program, index, 0, "empty method");
		goto done;
	}

	for(uint32_t addr = 0; addr < size; addr += insns[count - 1].size) {
		if(!chip_decode(code, size, addr, &insns[count])) {
			verify_error(program, index, addr, "invalid instruction");
			goto done;
		}
		at_addr[addr] = (int32_t)count++;
	}

	for(uint32_t i = 0; i < count; i++) {
		chip_insn_t *insn = &insns[i];
		int64_t      arg  = insn->operand;

		switch(insn->op) {
			case OP_JMP:
			case OP_JZ:
			case OP_JNZ: {
				if(arg < 0 || arg >= size || at_addr[arg] < 0) {
					verify_error(program, index, insn->addr, "jump to an invalid address");
					goto done;
				}
				insn->target = at_addr[arg];
			}
			break;
			case OP_CALL: {
				if(arg < 0 || arg >= program->nmethods) {
					verify_error(program, index, insn->addr, "call to an invalid method");
					goto done;
				}
			}
			break;
			case OP_CALLVIRT: {
				if(arg < 0 || arg >= program->nmethods || program->methods[arg].vslot == CHIP_NONE) {
					verify_error(program, index, insn->addr, "virtual call to an invalid method");
					goto done;
				}
			}
			break;
			case OP_LOAD:
			case OP_STORE: {
				if(arg < 0 || arg >= method->nlocals) {
					verify_error(program, index, insn->addr, "invalid local slot");
					goto done;
				}
			}
			break;
			case OP_LOAD_0: case OP_LOAD_1: case OP_LOAD_2:
			case OP_LOAD_3: case OP_LOAD_4: case OP_LOAD_5: {
				if((uint32_t)(insn->op - OP_LOAD_0) >= method->nlocals) {
					verify_error(program, index, insn->addr, "invalid local slot");
					goto done;
				}
			}
			break;
			case OP_STORE_0: case OP_STORE_1: case OP_STORE_2:
			case OP_STORE_3: case OP_STORE_4: case OP_STORE_5: {
				if((uint32_t)(insn->op - OP_STORE_0) >= method->nlocals) {
					verify_error(program, index, insn->addr, "invalid local slot");
					goto done;
				}
			}
			break;
			case OP_LDC: {
				if(arg < 0 || arg >= program->nconstants) {
					verify_error(program, index, insn->addr, "invalid constant");
					goto done;
				}
			}
			break;
			case OP_SYSCALL: {
				if(chip_syscall_argc(arg) < 0) {
					verify_error(program, index, insn->addr, "unknown syscall");
					goto done;
				}
			}
			break;
			case OP_NEW:
			case OP_INSTANCEOF:
			case OP_CHECKCAST: {
				if(arg < 0 || arg >= program->nclasses) {
					verify_error(program, index, insn->addr, "invalid class");
					goto done;
				}
			}
			break;
			case OP_GETSTATIC:
			case OP_PUTSTATIC: {
				if(arg < 0 || arg >= program->nstatics) {
					verify_error(program, index, insn->addr, "invalid static field");
					goto done;
				}
			}
			break;
			case OP_GETFIELD:
			case OP_PUTFIELD: {
				if(arg < 0 || arg >= CHIP_MAX_FIELDS) {
					verify_error(program, index, insn->addr, "invalid field");
					goto done;
				}
			}
			break;
			case OP_NEWARRAY: {
				if(arg != ARRAY_BYTES && arg != ARRAY_SLOTS) {
					verify_error(program, index, insn->addr, "invalid array kind");
					goto done;
				}
			}
			break;
			default:
			break;
		}
	}

	/* stack depth analysis */
	uint32_t pending   = 0;
	int32_t  max_stack = 0;

	insns[0].depth      = 0;
	worklist[pending++] = 0;

	while(pending > 0) {
		uint32_t     i     = worklist[--pending];
		chip_insn_t *insn  = &insns[i];
		int32_t      depth = insn->depth - insn_pops(program, insn);

		if(depth < 0) {
			verify_error(program, index, insn->addr, "stack underflow");
			goto done;
		}

		depth += chip_opcodes[insn->op].pushes;

		if(depth > CHIP_MAX_STACK) {
			verify_error(program, index, insn->addr, "stack overflow");
			goto done;
		}
		if(depth > max_stack) {
			max_stack = depth;
		}

		uint32_t successors[2];
		int      nsuccessors = 0;

		if(insn->op != OP_JMP && insn->op != OP_RET) {
			if(i + 1 >= count) {
				verify_error(program, index, insn->addr, "execution falls off the end of the method");
				goto done;
			}
			successors[nsuccessors++] = i + 1;
		}
		if(insn->target >= 0) {
			successors[nsuccessors++] = (uint32_t)insn->target;
		}

		for(int s = 0; s < nsuccessors; s++) {
			chip_insn_t *next = &insns[successors[s]];
			if(next->depth < 0) {
				next->depth = depth;
				worklist[pending++] = successors[s];
			} else if(next->depth != depth) {
				verify_error(program, index, next->addr, "inconsistent stack depth");
				goto done;
			}
		}
	}

	method->max_stack = (uint32_t)max_stack;
	ok = true;

done:
	free(at_addr);
	free(worklist);

	if(!ok) {
		free(insns);
		return false;
	}

	*insns_out = insns;
	*count_out = count;
	return true;
}

/*
	file I/O, little-endian
*/

static bool write_u32(FILE *fp, uint32_t value) {
	uint8_t bytes[4] = { value & 0xff, (value >> 8) & 0xff, (value >> 16) & 0xff, (value >> 24) & 0xff };
	return fwrite(bytes, 1, 4, fp) == 4;
}

static bool read_u32(FILE *fp, uint32_t *value) {
	uint8_t bytes[4];
	if(fread(bytes, 1, 4, fp) != 4) {
		return false;
	}
	*value = (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) | ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
	return true;
}

static bool write_bytes(FILE *fp, const void *data, uint32_t length) {
	return write_u32(fp, length) && fwrite(data, 1, length, fp) == length;
}

static bool read_bytes(FILE *fp, char **data, uint32_t *length) {
	if(!read_u32(fp, length) || *length > (1u << 30)) {
		return false;
	}
	*data = malloc(*length + 1);
	if(fread(*data, 1, *length, fp) != *length) {
		free(*data);
		*data = NULL;
		return false;
	}
	(*data)[*length] = '\0';
	return true;
}

/*
	The class table must be in depth-first order, so that every class's
	descendants directly follow it, and a class extends its parent's
	layout: at least as many fields, its vtable starts like the parent's
	with methods that take the same parameters. Computes each class's last
	descendant.
*/
static bool is_ancestor(const chip_program_t *program, uint32_t ancestor, uint32_t class) {
	while(class != CHIP_NONE && class != ancestor) {
		class = program->classes[class].parent;
	}
	return class == ancestor;
}

static bool check_classes(chip_program_t *program) {
	for(uint32_t i = 0; i < program->nclasses; i++) {
		chip_class_t *c = &program->classes[i];
		c->last = i;
		if(c->parent == CHIP_NONE) {
			continue;
		}
		chip_class_t *parent = &program->classes[c->parent];
		if(c->parent >= i || !is_ancestor(program, c->parent, i - 1) ||
		   c->nfields < parent->nfields || c->nvtable < parent->nvtable) {
			return false;
		}
		for(uint32_t s = 0; s < parent->nvtable; s++) {
			uint32_t a = parent->vtable[s], b = c->vtable[s];
			if(a != CHIP_NONE && b != CHIP_NONE && program->methods[a].nparams != program->methods[b].nparams) {
				return false;
			}
		}
	}
	for(uint32_t i = program->nclasses; i-- > 0; ) {
		uint32_t parent = program->classes[i].parent;
		if(parent != CHIP_NONE && program->classes[parent].last < program->classes[i].last) {
			program->classes[parent].last = program->classes[i].last;
		}
	}
	return true;
}

bool chip_program_write(const chip_program_t *program, const char *path) {
	FILE *fp = fopen(path, "wb");
	if(!fp) {
		return false;
	}

	bool ok = fwrite(CHIP_MAGIC, 1, CHIP_MAGIC_SIZE, fp) == CHIP_MAGIC_SIZE &&
	          write_u32(fp, CHIP_VERSION) &&
	          write_u32(fp, program->entry) &&
	          write_u32(fp, program->nmethods) &&
	          write_u32(fp, program->nconstants) &&
	          write_u32(fp, program->nclasses) &&
	          write_u32(fp, program->nstatics) &&
	          write_u32(fp, program->code_size);

	for(uint32_t i = 0; ok && i < program->nmethods; i++) {
		const chip_method_t *m = &program->methods[i];
		ok = write_bytes(fp, m->name, (uint32_t)strlen(m->name)) &&
		     write_u32(fp, m->code_offset) &&
		     write_u32(fp, m->code_size) &&
		     write_u32(fp, m->nparams) &&
		     write_u32(fp, m->nlocals) &&
		     write_u32(fp, m->vslot);
	}

	for(uint32_t i = 0; ok && i < program->nconstants; i++) {
		ok = write_bytes(fp, program->constants[i].data, program->constants[i].length);
	}

	for(uint32_t i = 0; ok && i < program->nclasses; i++) {
		const chip_class_t *c = &program->classes[i];
		ok = write_bytes(fp, c->name, (uint32_t)strlen(c->name)) &&
		     write_u32(fp, c->parent) &&
		     write_u32(fp, c->nfields) &&
		     write_u32(fp, c->nvtable);
		for(uint32_t s = 0; ok && s < c->nvtable; s++) {
			ok = write_u32(fp, c->vtable[s]);
		}
	}

	ok = ok && fwrite(program->code, 1, program->code_size, fp) == program->code_size;

	return fclose(fp) == 0 && ok;
}

/* a program compiled with -s has empty names: call each method and class by its index, like #12 */
static void name_by_index(char **name, uint32_t index) {
	if((*name)[0] == '\0') {
		free(*name);
		*name = malloc(16);
		snprintf(*name, 16, "#%u", index);
	}
}

bool chip_program_read(chip_program_t *program, const char *path) {
	memset(program, 0, sizeof(*program));

	FILE *fp = fopen(path, "rb");
	if(!fp) {
		fprintf(stderr, "error: cannot open %s\n", path);
		return false;
	}

	char     magic[CHIP_MAGIC_SIZE];
	uint32_t version = 0;
	bool     ok      = fread(magic, 1, CHIP_MAGIC_SIZE, fp) == CHIP_MAGIC_SIZE &&
	                   memcmp(magic, CHIP_MAGIC, CHIP_MAGIC_SIZE) == 0;

	if(!ok) {
		fprintf(stderr, "error: %s is not a chip program\n", path);
		fclose(fp);
		return false;
	}

	if(!read_u32(fp, &version) || version != CHIP_VERSION) {
		fprintf(stderr, "error: %s has bytecode version %u, expected %u (recompile it)\n", path, version, CHIP_VERSION);
		fclose(fp);
		return false;
	}

	ok = read_u32(fp, &program->entry) &&
	     read_u32(fp, &program->nmethods) &&
	     read_u32(fp, &program->nconstants) &&
	     read_u32(fp, &program->nclasses) &&
	     read_u32(fp, &program->nstatics) &&
	     read_u32(fp, &program->code_size) &&
	     program->nmethods > 0 && program->nmethods <= (1u << 24) &&
	     program->nconstants <= (1u << 24) &&
	     program->nclasses <= CHIP_MAX_CLASSES &&
	     program->nstatics <= CHIP_MAX_STATICS &&
	     program->code_size <= (1u << 30);

	if(ok) {
		program->methods   = calloc(program->nmethods, sizeof(chip_method_t));
		program->constants = calloc(program->nconstants + 1, sizeof(chip_constant_t));
		program->classes   = calloc(program->nclasses + 1, sizeof(chip_class_t));
	}

	for(uint32_t i = 0; ok && i < program->nmethods; i++) {
		chip_method_t *m = &program->methods[i];
		uint32_t       length;
		ok = read_bytes(fp, &m->name, &length) &&
		     read_u32(fp, &m->code_offset) &&
		     read_u32(fp, &m->code_size) &&
		     read_u32(fp, &m->nparams) &&
		     read_u32(fp, &m->nlocals) &&
		     read_u32(fp, &m->vslot) &&
		     m->nparams >= 1 && m->nparams <= m->nlocals && m->nlocals <= CHIP_MAX_LOCALS &&
		     m->code_offset <= program->code_size &&
		     m->code_size <= program->code_size - m->code_offset;
		if(ok) {
			name_by_index(&m->name, i);
		}
	}

	for(uint32_t i = 0; ok && i < program->nconstants; i++) {
		ok = read_bytes(fp, &program->constants[i].data, &program->constants[i].length);
	}

	for(uint32_t i = 0; ok && i < program->nclasses; i++) {
		chip_class_t *c = &program->classes[i];
		uint32_t      length;
		ok = read_bytes(fp, &c->name, &length) &&
		     read_u32(fp, &c->parent) &&
		     read_u32(fp, &c->nfields) &&
		     read_u32(fp, &c->nvtable) &&
		     c->nfields <= CHIP_MAX_FIELDS &&
		     c->nvtable <= CHIP_MAX_FIELDS;
		if(ok) {
			name_by_index(&c->name, i);
			c->vtable = calloc(c->nvtable + 1, sizeof(uint32_t));
		}
		for(uint32_t s = 0; ok && s < c->nvtable; s++) {
			ok = read_u32(fp, &c->vtable[s]) && (c->vtable[s] == CHIP_NONE || c->vtable[s] < program->nmethods);
		}
	}

	ok = ok && check_classes(program);

	if(ok) {
		program->code = malloc(program->code_size + 1);
		ok = fread(program->code, 1, program->code_size, fp) == program->code_size;
	}

	ok = ok && program->entry < program->nmethods && program->methods[program->entry].nparams == 1;

	fclose(fp);

	if(!ok) {
		fprintf(stderr, "error: %s is corrupt\n", path);
		chip_program_free(program);
		return false;
	}

	return true;
}

/* -s: empty the names of the methods and classes, like gcc -s drops the symbol table */
void chip_program_strip(chip_program_t *program) {
	for(uint32_t i = 0; i < program->nmethods; i++) {
		program->methods[i].name[0] = '\0';
	}
	for(uint32_t i = 0; i < program->nclasses; i++) {
		program->classes[i].name[0] = '\0';
	}
}

void chip_program_free(chip_program_t *program) {
	for(uint32_t i = 0; program->methods && i < program->nmethods; i++) {
		free(program->methods[i].name);
	}
	for(uint32_t i = 0; program->constants && i < program->nconstants; i++) {
		free(program->constants[i].data);
	}
	for(uint32_t i = 0; program->classes && i < program->nclasses; i++) {
		free(program->classes[i].name);
		free(program->classes[i].vtable);
	}
	free(program->methods);
	free(program->constants);
	free(program->classes);
	free(program->code);
	memset(program, 0, sizeof(*program));
}

/*
	disassembler
*/

static void print_escaped(FILE *out, const char *data, uint32_t length) {
	fputc('"', out);
	for(uint32_t i = 0; i < length && i < 48; i++) {
		unsigned char c = (unsigned char)data[i];
		switch(c) {
			case '\n': fputs("\\n", out);  break;
			case '\r': fputs("\\r", out);  break;
			case '\t': fputs("\\t", out);  break;
			case '"':  fputs("\\\"", out); break;
			case '\\': fputs("\\\\", out); break;
			default:
				if(c < 32 || c > 126) {
					fprintf(out, "\\x%02x", c);
				} else {
					fputc(c, out);
				}
			break;
		}
	}
	fputs(length > 48 ? "\"..." : "\"", out);
}

/* "#index name", or just "#index" for a program compiled with -s */
static void print_reference(FILE *out, uint64_t index, const char *name, const char *separator) {
	fprintf(out, "#%" PRIu64, index);
	if(name[0] != '#') {
		fprintf(out, "%s%s", separator, name);
	}
}

bool chip_program_disasm(chip_program_t *program, FILE *out) {
	bool ok = true;

	for(uint32_t c = 0; c < program->nclasses; c++) {
		chip_class_t *class = &program->classes[c];
		fputs("class ", out);
		print_reference(out, c, class->name, " ");
		if(class->parent != CHIP_NONE) {
			fputs(" extends ", out);
			print_reference(out, class->parent, program->classes[class->parent].name, " ");
		}
		fprintf(out, "  (fields %u)\n", class->nfields);
		for(uint32_t s = 0; s < class->nvtable; s++) {
			if(class->vtable[s] != CHIP_NONE) {
				fprintf(out, "    slot %u: ", s);
				print_reference(out, class->vtable[s], program->methods[class->vtable[s]].name, " ");
				fputc('\n', out);
			}
		}
	}
	if(program->nclasses > 0) {
		fputc('\n', out);
	}

	for(uint32_t m = 0; m < program->nmethods; m++) {
		chip_method_t *method = &program->methods[m];
		chip_insn_t   *insns;
		uint32_t       count;

		if(!chip_method_decode(program, m, &insns, &count)) {
			ok = false;
			continue;
		}

		bool *is_target = calloc(count, sizeof(bool));
		for(uint32_t i = 0; i < count; i++) {
			if(insns[i].target >= 0) {
				is_target[insns[i].target] = true;
			}
		}

		fprintf(out, "%smethod ", m == program->entry ? "entry " : "");
		print_reference(out, m, method->name, " ");
		fprintf(out, "  (params %u, locals %u, stack %u, %u bytes",
			method->nparams, method->nlocals, method->max_stack, method->code_size);
		if(method->vslot != CHIP_NONE) {
			fprintf(out, ", virtual slot %u", method->vslot);
		}
		fputs(")\n", out);

		for(uint32_t i = 0; i < count; i++) {
			chip_insn_t *insn = &insns[i];

			if(is_target[i]) {
				fprintf(out, "  L%04x:\n", insn->addr);
			}

			fprintf(out, "    %04x  %-9s", insn->addr, chip_opcodes[insn->op].mnemonic);

			switch(insn->op) {
				case OP_JMP:
				case OP_JZ:
				case OP_JNZ:
					fprintf(out, "L%04" PRIx64, insn->operand);
				break;
				case OP_CALL:
				case OP_CALLVIRT:
					print_reference(out, (uint64_t)insn->operand, program->methods[insn->operand].name, "  ; ");
				break;
				case OP_NEW:
				case OP_INSTANCEOF:
				case OP_CHECKCAST:
					print_reference(out, (uint64_t)insn->operand, program->classes[insn->operand].name, "  ; ");
				break;
				case OP_SYSCALL:
					fprintf(out, "%" PRId64 "  ; %s", insn->operand, chip_syscall_name(insn->operand));
				break;
				case OP_LDC:
					fprintf(out, "#%" PRId64 "  ; ", insn->operand);
					print_escaped(out, program->constants[insn->operand].data, program->constants[insn->operand].length);
				break;
				case OP_FPUSH: {
					double value;
					memcpy(&value, &insn->operand, sizeof(value));
					fprintf(out, "%g", value);
				}
				break;
				case OP_NEWARRAY:
					fputs(insn->operand == ARRAY_BYTES ? "bytes" : "slots", out);
				break;
				default:
					if(chip_opcodes[insn->op].has_operand) {
						fprintf(out, "%" PRId64, insn->operand);
					}
				break;
			}

			if(insn->depth < 0) {
				fputs("  ; unreachable", out);
			}
			fputc('\n', out);
		}
		fputc('\n', out);

		free(is_target);
		free(insns);
	}

	return ok;
}
