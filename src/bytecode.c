/*
	Chip bytecode: encoding, file format, verifier and disassembler.
	See bytecode.h for the description of the format.
*/

#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include "bytecode.h"

#define DEFINE_OP(name, mnemonic, format) [name] = { mnemonic, format },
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

static bool verify_error(const chip_program_t *program, uint32_t index, uint32_t addr, const char *message) {
	fprintf(stderr, "bytecode error in %s at %04x: %s\n", program->methods[index].name, addr, message);
	return false;
}

void chip_code_free(chip_code_t *code) {
	free(code->insns);
	free(code->tables);
	memset(code, 0, sizeof(*code));
}

/* registers a call or syscall uses from its first argument on: 'this' and the parameters, or the syscall's arguments */
static int64_t call_registers(const chip_program_t *program, const chip_insn_t *insn) {
	if(insn->op == OP_SYSCALL) {
		int argc = chip_syscall_argc(insn->arg[1]);
		return argc > 0 ? argc : 1;
	}
	return program->methods[insn->arg[1]].nparams;
}

void chip_insn_registers(const chip_program_t *program, const chip_insn_t *insn, chip_registers_t *use) {
	memset(use, 0, sizeof(*use));
	use->clobbered = -1;

	const char *format = chip_opcodes[insn->op].format;
	for(int n = 0; format[n] && format[n] != 't'; n++) {
		switch(format[n]) {
			case 'r': use->reads[use->nreads++] = insn->arg[n]; break;
			case 'd': use->writes[use->nwrites++] = insn->arg[n]; break;
			case 'b': {
				use->args  = insn->arg[n];
				use->nargs = insn->op == OP_SYSCALL ? chip_syscall_argc(insn->arg[1]) : (int64_t)program->methods[insn->arg[1]].nparams;
				use->writes[use->nwrites++] = insn->arg[n];
				if(insn->op != OP_SYSCALL) {
					use->clobbered = insn->arg[n] + 1;
				}
			}
			break;
			case 'o': {
				use->object  = insn->arg[n];
				use->nobject = CHIP_LOCAL_HEADER + program->classes[insn->arg[1]].nfields;
			}
			break;
			default:
			break;
		}
	}
}

static bool is_set(const uint64_t *set, int64_t r) {
	return (set[r / 64] >> (r % 64)) & 1;
}

static void set_bit(uint64_t *set, int64_t r, bool value) {
	set[r / 64] = (set[r / 64] & ~((uint64_t)1 << (r % 64))) | ((uint64_t)value << (r % 64));
}

/*
	Registers after the parameters start undefined, so every path must
	write a register before it is read. written[i] is the set of registers
	written on every path to instruction i, computed from the start until
	nothing changes; instructions no path reaches keep the full set.
*/
static const char *check_initialized(const chip_program_t *program, const chip_method_t *method, chip_code_t *code, uint32_t *at) {
	size_t    words    = (method->nregs + 63) / 64 + 1;
	uint64_t *written  = malloc(sizeof(uint64_t) * words * (code->count + 1));
	uint64_t *out      = malloc(sizeof(uint64_t) * words);
	uint32_t *worklist = malloc(sizeof(uint32_t) * (code->count + 1));
	bool     *pending  = calloc(code->count + 1, sizeof(bool));
	uint32_t  npending = 0;
	const char *problem = NULL;

	memset(written, 0xff, sizeof(uint64_t) * words * code->count);
	memset(written, 0, sizeof(uint64_t) * words);
	for(uint32_t r = 0; r < method->nparams; r++) {
		set_bit(written, r, true);
	}
	worklist[npending++] = 0;
	pending[0] = true;

	while(npending > 0) {
		uint32_t          i    = worklist[--npending];
		chip_insn_t      *insn = &code->insns[i];
		chip_registers_t  use;

		pending[i] = false;
		memcpy(out, written + words * i, sizeof(uint64_t) * words);
		chip_insn_registers(program, insn, &use);
		for(int64_t r = use.clobbered; r >= 0 && r < method->nregs; r++) {
			set_bit(out, r, false);
		}
		for(int w = 0; w < use.nwrites; w++) {
			set_bit(out, use.writes[w], true);
		}
		for(int64_t r = use.object; r < use.object + use.nobject; r++) {
			set_bit(out, r, true);
		}

		/* the successors: the next instruction, the jump target, the table */
		uint32_t successors[2];
		uint32_t nsuccessors = 0;
		if(insn->op != OP_J && insn->op != OP_RET && insn->op != OP_SWITCH && i + 1 < code->count) {
			successors[nsuccessors++] = i + 1;
		}
		if(insn->target >= 0) {
			successors[nsuccessors++] = (uint32_t)insn->target;
		}
		for(uint32_t s = 0; s < nsuccessors + insn->ntable; s++) {
			uint32_t  next    = s < nsuccessors ? successors[s] : (uint32_t)insn->table[s - nsuccessors];
			uint64_t *into    = written + words * next;
			bool      changed = false;
			for(size_t w = 0; w < words; w++) {
				changed  = changed || (into[w] & out[w]) != into[w];
				into[w] &= out[w];
			}
			if(changed && !pending[next]) {
				pending[next] = true;
				worklist[npending++] = next;
			}
		}
	}

	for(uint32_t i = 0; i < code->count && !problem; i++) {
		chip_registers_t  use;
		uint64_t         *before = written + words * i;
		chip_insn_registers(program, &code->insns[i], &use);
		for(int r = 0; r < use.nreads && !problem; r++) {
			problem = is_set(before, use.reads[r]) ? NULL : "register read before it is written";
		}
		for(int64_t r = use.args; r < use.args + use.nargs && !problem; r++) {
			problem = is_set(before, r) ? NULL : "call argument read before it is written";
		}
		if(problem) {
			*at = code->insns[i].addr;
		}
	}

	free(written);
	free(out);
	free(worklist);
	free(pending);
	return problem;
}

/*
	Decodes one method and verifies it: every operand in range, jumps that
	land on instructions, calls whose arguments fit in the frame, registers
	written before they are read and a last instruction that does not fall
	through. A jump operand becomes the index of the instruction it lands
	on.
*/
bool chip_method_decode(chip_program_t *program, uint32_t index, chip_code_t *out) {
	chip_method_t *method = &program->methods[index];
	const uint8_t *code   = program->code + method->code_offset;
	uint32_t       size   = method->code_size;
	int64_t        nregs  = method->nregs;

	chip_code_t decoded   = { 0 };
	int32_t    *at_addr   = malloc(sizeof(int32_t) * (size + 1));
	uint32_t   *table_at  = malloc(sizeof(uint32_t) * (size + 1));
	uint32_t    ntables   = 0;
	uint32_t    capacity  = 0;
	bool        ok        = false;

	decoded.insns = malloc(sizeof(chip_insn_t) * (size + 1));
	for(uint32_t i = 0; i <= size; i++) {
		at_addr[i] = -1;
	}

	if(size == 0) {
		verify_error(program, index, 0, "empty method");
		goto done;
	}

	/* decode, with jump targets still byte offsets */
	for(uint32_t addr = 0; addr < size; ) {
		chip_insn_t *insn = &decoded.insns[decoded.count];
		uint32_t     pos  = addr;

		if(code[pos] >= OP_COUNT) {
			verify_error(program, index, addr, "invalid instruction");
			goto done;
		}
		memset(insn, 0, sizeof(*insn));
		insn->op     = (opcode_t)code[pos++];
		insn->addr   = addr;
		insn->target = -1;

		int n = 0;
		for(const char *f = chip_opcodes[insn->op].format; *f; f++) {
			int64_t value;
			if(!leb128_decode(code, size, &pos, &value)) {
				verify_error(program, index, addr, "invalid instruction");
				goto done;
			}
			if(*f != 't') {
				insn->arg[n++] = value;
				continue;
			}
			/* a jump table: the count, then the default and the targets */
			if(value < 0 || value > size) {
				verify_error(program, index, addr, "invalid jump table");
				goto done;
			}
			table_at[decoded.count] = ntables;
			insn->ntable = (uint32_t)value + 1;
			for(uint32_t t = 0; t < insn->ntable; t++) {
				int64_t target;
				if(!leb128_decode(code, size, &pos, &target) || target < 0 || target >= size) {
					verify_error(program, index, addr, "jump to an invalid address");
					goto done;
				}
				if(ntables == capacity) {
					capacity = capacity ? capacity * 2 : 64;
					decoded.tables = realloc(decoded.tables, sizeof(int32_t) * capacity);
				}
				decoded.tables[ntables++] = (int32_t)target;
			}
		}

		insn->size = pos - addr;
		at_addr[addr] = (int32_t)decoded.count++;
		addr = pos;
	}

	/* check the operands */
	for(uint32_t i = 0; i < decoded.count; i++) {
		chip_insn_t *insn = &decoded.insns[i];
		const char  *problem = NULL;
		int          n = 0;

		for(const char *f = chip_opcodes[insn->op].format; *f && !problem; f++) {
			if(*f == 't') {
				insn->table = decoded.tables + table_at[i];
				for(uint32_t t = 0; t < insn->ntable && !problem; t++) {
					int32_t target = at_addr[insn->table[t]];
					if(target < 0) {
						problem = "jump to an invalid address";
					}
					insn->table[t] = target;
				}
				continue;
			}
			int64_t value = insn->arg[n++];
			switch(*f) {
				case 'd':
				case 'r':
					if(value < 0 || value >= nregs) {
						problem = "invalid register";
					}
				break;
				case 'l':
					if(value < 0 || value >= size || at_addr[value] < 0) {
						problem = "jump to an invalid address";
					} else {
						insn->target = at_addr[value];
					}
				break;
				case 'm':
					if(value < 0 || value >= program->nmethods) {
						problem = "call to an invalid method";
					} else if(insn->op == OP_CALLVIRT && program->methods[value].vslot == CHIP_NONE) {
						problem = "virtual call to an invalid method";
					}
				break;
				case 'y':
					if(chip_syscall_argc(value) < 0) {
						problem = "unknown syscall";
					}
				break;
				case 'c':
					if(value < 0 || value >= program->nclasses) {
						problem = "invalid class";
					}
				break;
				case 'k':
					if(value < 0 || value >= program->nconstants) {
						problem = "invalid constant";
					}
				break;
				case 'f':
					if(value < 0 || value >= CHIP_MAX_FIELDS) {
						problem = "invalid field";
					}
				break;
				case 's':
					if(value < 0 || value >= program->nstatics) {
						problem = "invalid static field";
					}
				break;
				case 'a':
					if(value != ARRAY_BYTES && value != ARRAY_SLOTS) {
						problem = "invalid array kind";
					}
				break;
				default:
				break;
			}
		}

		/* the operands that depend on others: the registers of a call, the frame space of a local object */
		/* a call's frame starts above the caller's, which the checks for stack overflow need */
		if(!problem && (insn->op == OP_CALL || insn->op == OP_CALLVIRT || insn->op == OP_SYSCALL)) {
			if(insn->arg[0] < (insn->op == OP_SYSCALL ? 0 : 1) || insn->arg[0] + call_registers(program, insn) > nregs) {
				problem = "call arguments outside the frame";
			}
		}
		if(!problem && insn->op == OP_NEWLOCAL) {
			int64_t first = insn->arg[2];
			if(first < method->nparams || first + CHIP_LOCAL_HEADER + program->classes[insn->arg[1]].nfields > nregs) {
				problem = "local object outside the frame";
			}
		}
		if(problem) {
			verify_error(program, index, insn->addr, problem);
			goto done;
		}
	}

	opcode_t last = decoded.insns[decoded.count - 1].op;
	if(last != OP_J && last != OP_RET && last != OP_SWITCH) {
		verify_error(program, index, decoded.insns[decoded.count - 1].addr, "execution falls off the end of the method");
		goto done;
	}

	uint32_t    at;
	const char *problem = check_initialized(program, method, &decoded, &at);
	if(problem) {
		verify_error(program, index, at, problem);
		goto done;
	}

	ok = true;

done:
	free(at_addr);
	free(table_at);

	if(!ok) {
		chip_code_free(&decoded);
		return false;
	}

	*out = decoded;
	return true;
}

/*
	reading programs, little-endian
*/

static bool read_u32(FILE *fp, uint32_t *value) {
	uint8_t bytes[4];
	if(fread(bytes, 1, 4, fp) != 4) {
		return false;
	}
	*value = (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) | ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
	return true;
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
		     read_u32(fp, &m->nregs) &&
		     read_u32(fp, &m->vslot) &&
		     m->nparams >= 1 && m->nparams <= m->nregs && m->nregs <= CHIP_MAX_REGS &&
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

static void print_target(FILE *out, chip_code_t *code, int32_t target) {
	fprintf(out, "L%04x", code->insns[target].addr);
}

/* the operands, then a comment naming the methods, classes and constants they refer to */
static void print_insn(FILE *out, chip_program_t *program, chip_code_t *code, chip_insn_t *insn) {
	const char *format = chip_opcodes[insn->op].format;
	int         n      = 0;

	fprintf(out, "%-10s", chip_opcodes[insn->op].mnemonic);
	for(const char *f = format; *f; f++) {
		if(f != format) {
			fputs(", ", out);
		}
		if(*f == 't') {
			fprintf(out, "%u, ", insn->ntable - 1);
			for(uint32_t t = 0; t < insn->ntable; t++) {
				fputs(t == 0 ? "" : t == 1 ? " [" : " ", out);
				print_target(out, code, insn->table[t]);
			}
			fputs(insn->ntable > 1 ? "]" : "", out);
			continue;
		}
		int64_t value = insn->arg[n++];
		switch(*f) {
			case 'd': case 'r': case 'b': case 'o':
				fprintf(out, "r%" PRId64, value);
			break;
			case 'l':
				print_target(out, code, insn->target);
			break;
			case 'a':
				fputs(value == ARRAY_BYTES ? "bytes" : "slots", out);
			break;
			case 'm': case 'c': case 'k': case 's': case 'f':
				fprintf(out, "#%" PRId64, value);
			break;
			default:
				fprintf(out, "%" PRId64, value);
			break;
		}
	}

	n = 0;
	for(const char *f = format; *f; f++) {
		if(*f == 't') {
			continue;
		}
		int64_t value = insn->arg[n++];
		switch(*f) {
			case 'm':
				if(program->methods[value].name[0] != '#') {
					fprintf(out, "  ; %s", program->methods[value].name);
				}
			break;
			case 'c':
				if(program->classes[value].name[0] != '#') {
					fprintf(out, "  ; %s", program->classes[value].name);
				}
			break;
			case 'k':
				fputs("  ; ", out);
				print_escaped(out, program->constants[value].data, program->constants[value].length);
			break;
			case 'y':
				fprintf(out, "  ; %s", chip_syscall_name(value));
			break;
			default:
			break;
		}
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
		chip_code_t    code;

		if(!chip_method_decode(program, m, &code)) {
			ok = false;
			continue;
		}

		bool *is_target = calloc(code.count, sizeof(bool));
		for(uint32_t i = 0; i < code.count; i++) {
			if(code.insns[i].target >= 0) {
				is_target[code.insns[i].target] = true;
			}
			for(uint32_t t = 0; t < code.insns[i].ntable; t++) {
				is_target[code.insns[i].table[t]] = true;
			}
		}

		fprintf(out, "%smethod ", m == program->entry ? "entry " : "");
		print_reference(out, m, method->name, " ");
		fprintf(out, "  (params %u, registers %u, %u bytes", method->nparams, method->nregs, method->code_size);
		if(method->vslot != CHIP_NONE) {
			fprintf(out, ", virtual slot %u", method->vslot);
		}
		fputs(")\n", out);

		for(uint32_t i = 0; i < code.count; i++) {
			if(is_target[i]) {
				fprintf(out, "  L%04x:\n", code.insns[i].addr);
			}
			fprintf(out, "    %04x  ", code.insns[i].addr);
			print_insn(out, program, &code, &code.insns[i]);
			fputc('\n', out);
		}
		fputc('\n', out);

		free(is_target);
		chip_code_free(&code);
	}

	return ok;
}
