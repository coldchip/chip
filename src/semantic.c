#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "chip.h"
#include "bytecode.h"
#include "parse.h"
#include "varscope.h"
#include "semantic.h"
#include "type.h"

/*
	Chip semantic analyzer
*/

static ty_t        *current_class  = NULL;
static ty_method_t *current_method = NULL;
static int          loop_depth     = 0;     /* loops around the statement, for continue */
static int          break_depth    = 0;     /* loops and switches around the statement, for break */
static node_t      *allowed_super  = NULL;  /* the super(...) call that starts the constructor being checked */

static ty_t       **classes        = NULL;  /* every class, depth first: each class is followed by the ones that extend it */
static int          nclasses       = 0;
static int          nstatics       = 0;

static ty_t        *walk(node_t *node);
static ty_t        *walk_value(node_t *node);
static void         walk_stmt(node_t *node);

/*
	types
*/

/* a type parameter of the class being checked */
static ty_t *find_param(const char *name) {
	for(int i = 0; current_class && i < current_class->nparams; i++) {
		if(strcmp(current_class->params[i]->name, name) == 0) {
			return current_class->params[i];
		}
	}
	return NULL;
}

static ty_t *resolve_type(node_t *type) {
	ty_t *ty = find_param(type->token->data);
	if(!ty) {
		ty = type_get(type->token->data);
	}
	if(!ty) {
		error_at(type->token, "unknown type %s", type->token->data);
	}

	int nargs = (int)list_size(&type->bodylist);
	if(ty->nparams > 0 || nargs > 0) {
		if(ty->nparams == 0) {
			error_at(type->token, "%s is not generic, it takes no type arguments", ty->name);
		}
		if(nargs != ty->nparams) {
			error_at(type->token, "%s needs %d type argument%s", ty->name, ty->nparams, ty->nparams == 1 ? "" : "s");
		}

		ty_t **args = xmalloc(sizeof(ty_t *) * nargs);
		int    i    = 0;
		for(list_node_t *a = list_begin(&type->bodylist); a != list_end(&type->bodylist); a = list_next(a)) {
			node_t *arg = (node_t *)a;
			args[i] = resolve_type(arg);
			if(!type_is_reference(args[i])) {
				error_at(arg->token, "type argument must be a class or an array, not %s", args[i]->name);
			}
			i++;
		}
		ty = type_instantiate(ty, args);
		free(args);
	}

	for(int i = 0; i < type->array_depth; i++) {
		if(ty->kind == TY_VOID) {
			error_at(type->token, "cannot make an array of void");
		}
		ty = type_array_of(ty);
	}
	return ty;
}

static ty_t *resolve_value_type(node_t *type, const char *what) {
	ty_t *ty = resolve_type(type);
	if(ty->kind == TY_VOID) {
		error_at(type->token, "%s cannot be void", what);
	}
	return ty;
}

/* the node is replaced by an ND_CAST that converts it to 'to' */
static node_t *new_cast(node_t *node, ty_t *to) {
	node_t *cast = new_node(ND_CAST, node->token);
	cast->body = node;
	cast->ty   = to;
	return cast;
}

/* replaces an element of an intrusive list */
static void list_replace(node_t *old, node_t *replacement) {
	list_insert(&old->node, replacement);
	list_remove(&old->node);
}

/* converts *slot to 'to', inserting an implicit conversion; 'what' describes the context for errors */
static void coerce(node_t **slot, ty_t *to, const char *what) {
	node_t *node = *slot;

	/* like Java, an integer constant that fits converts to char: buffer[0] = 65; */
	if(node->type == ND_NUMBER && to->kind == TY_CHAR && node->value >= 0 && node->value <= 255) {
		node->ty = to;
		return;
	}

	if(!type_assignable(node->ty, to)) {
		error_at(node->token, "%s: cannot convert %s to %s", what, node->ty->name, to->name);
	}
	if(node->ty != to) {
		*slot = new_cast(node, to);
	}
}

static void coerce_in_list(node_t *node, ty_t *to, const char *what) {
	node_t *converted = node;
	coerce(&converted, to, what);
	if(converted != node) {
		list_replace(node, converted);
	}
}

static bool is_condition_type(ty_t *ty) {
	return type_is_integer(ty) || type_is_reference(ty);
}

static void check_condition(node_t *node) {
	ty_t *ty = walk_value(node);
	if(!is_condition_type(ty)) {
		error_at(node->token, "condition must be an integer or a reference, not %s", ty->name);
	}
}

/* char is promoted to int by arithmetic, like Java */
static ty_t *promote(ty_t *ty) {
	return ty->kind == TY_CHAR ? type_builtin(TY_INT) : ty;
}

static const char *operator_name(node_type_t type) {
	switch(type) {
		case ND_ADD:    return "+";
		case ND_SUB:    return "-";
		case ND_MUL:    return "*";
		case ND_DIV:    return "/";
		case ND_MOD:    return "%";
		case ND_BITAND: return "&";
		case ND_BITOR:  return "|";
		case ND_BITXOR: return "^";
		case ND_SHL:    return "<<";
		case ND_SHR:    return ">>";
		default:        return "?";
	}
}

static bool is_integer_operator(node_type_t type) {
	return type == ND_BITAND || type == ND_BITOR || type == ND_BITXOR || type == ND_SHL || type == ND_SHR;
}

/*
	method calls
*/

static ty_method_t *resolve_call(token_t *token, ty_t *class, const char *name, node_t *args, const char *display) {
	int    nargs = (int)list_size(&args->bodylist);
	ty_t **types = xmalloc(sizeof(ty_t *) * (nargs + 1));
	int    i     = 0;

	for(list_node_t *a = list_begin(&args->bodylist); a != list_end(&args->bodylist); a = list_next(a)) {
		types[i++] = walk_value((node_t *)a);
	}

	bool         ambiguous;
	ty_method_t *method = type_resolve_method(class, name, types, nargs, &ambiguous);

	if(!method) {
		char *wanted = type_signature("", display, types, nargs);
		if(ambiguous) {
			error_at(token, "call to %s.%s is ambiguous", class->name, wanted);
		}
		fprintf(stderr, "%s:%d: error: no method %s.%s", token->file, token->line, class->name, wanted);
		if(type_has_method(class, name)) {
			fprintf(stderr, ", candidates are:");
			for(ty_method_t *candidate = type_next_candidate(class, name, NULL); candidate; candidate = type_next_candidate(class, name, candidate)) {
				fprintf(stderr, "\n    %s", candidate->signature);
			}
		}
		fprintf(stderr, "\n");
		exit(1);
	}

	/* convert the arguments to the parameter types */
	i = 0;
	for(list_node_t *a = list_begin(&args->bodylist); a != list_end(&args->bodylist); ) {
		list_node_t *next_arg = list_next(a);
		coerce_in_list((node_t *)a, type_subst(class, method->params[i++]), "argument");
		a = next_arg;
	}

	free(types);
	return method;
}

/* a + b on an object calls the method operator+ of a's class */
/*
	The constructor without parameters that runs when an object of 'class'
	is made without arguments: its own, or for a class without constructors
	its parent's, and so on. NULL if no class on the way has constructors.
*/
static ty_method_t *default_constructor(ty_t *class, token_t *token) {
	for(; class; class = class->parent) {
		if(type_has_own_method(class, "constructor")) {
			ty_method_t *constructor = type_find_exact(class, "constructor", NULL, 0);
			if(!constructor) {
				error_at(token, "class %s has no constructor without parameters", class->name);
			}
			return constructor;
		}
	}
	return NULL;
}

/* the constructor that new C(args) and super(args) run, NULL for none */
static ty_method_t *find_constructor(token_t *token, ty_t *class, node_t *args) {
	if(type_has_own_method(class, "constructor")) {
		return resolve_call(token, class, "constructor", args, "constructor");
	}
	if(!list_empty(&args->bodylist)) {
		error_at(token, "class %s has no constructor", class->name);
	}
	return default_constructor(type_base(class)->parent, token);
}

static ty_t *walk_operator_call(node_t *node, ty_t *left) {
	const char *name = operator_name(node->type);

	if(!type_has_method(left, name)) {
		error_at(node->token, "class %s has no operator%s", left->name, name);
	}

	node_t *args = new_node(ND_ARG, node->token);
	list_insert(list_end(&args->bodylist), node->right);

	char display[32];
	snprintf(display, sizeof(display), "operator%s", name);

	ty_method_t *method = resolve_call(node->token, left, name, args, display);

	node->type   = ND_CALL;
	node->body   = node->left;
	node->args   = args;
	node->left   = NULL;
	node->right  = NULL;
	node->method = method;
	node->ty     = type_subst(left, method->type);
	return node->ty;
}

/*
	expressions
*/

static void check_lvalue(node_t *node) {
	switch(node->type) {
		case ND_VARIABLE: {
			if(node->is_class) {
				error_at(node->token, "cannot assign to class %s", node->token->data);
			}
			if(strcmp(node->token->data, "this") == 0) {
				error_at(node->token, "cannot assign to this");
			}
		}
		break;
		case ND_MEMBER: {
			if(node->body->ty->kind == TY_ARRAY) {
				error_at(node->token, "the length of an array cannot be assigned");
			}
		}
		break;
		case ND_INDEX:
		break;
		default: {
			error_at(node->token, "cannot assign to this expression");
		}
	}
}

/* walks an expression that must produce a value */
static ty_t *walk_value(node_t *node) {
	ty_t *ty = walk(node);
	if(node->is_class) {
		error_at(node->token, "%s is a class, not a value", node->token->data);
	}
	if(ty->kind == TY_VOID) {
		error_at(node->token, "expression has no value (it is void)");
	}
	return ty;
}

static ty_t *walk_binary_arithmetic(node_t *node) {
	ty_t *left  = walk_value(node->left);
	ty_t *right = walk_value(node->right);

	if(left->kind == TY_CLASS) {
		return walk_operator_call(node, left);
	}

	if(!type_is_numeric(left) || !type_is_numeric(right)) {
		error_at(node->token, "operator %s needs numbers, not %s and %s", operator_name(node->type), left->name, right->name);
	}

	if(is_integer_operator(node->type) && (!type_is_integer(left) || !type_is_integer(right))) {
		error_at(node->token, "operator %s needs integers, not %s and %s", operator_name(node->type), left->name, right->name);
	}

	ty_t *common = promote(type_common(left, right));
	coerce(&node->left, common, "operand");
	coerce(&node->right, common, "operand");
	node->ty = common;
	return common;
}

static ty_t *walk_comparison(node_t *node) {
	ty_t *left  = walk_value(node->left);
	ty_t *right = walk_value(node->right);
	ty_t *common;

	if(type_is_numeric(left) && type_is_numeric(right)) {
		common = promote(type_common(left, right));
	} else {
		common = type_common(left, right);
		if(!common || (node->type != ND_EQ && node->type != ND_NE)) {
			error_at(node->token, "cannot compare %s with %s", left->name, right->name);
		}
	}

	coerce(&node->left, common, "operand");
	coerce(&node->right, common, "operand");
	node->ty = type_builtin(TY_INT);
	return node->ty;
}

static ty_t *walk_compound(node_t *node) {
	ty_t *target = walk_value(node->left);
	check_lvalue(node->left);

	ty_t *value = walk_value(node->right);

	if(target->kind == TY_CLASS) {
		/* s += x is s = s.operator+(x), the result must fit back into s */
		const char *name = operator_name(node->op);
		if(!type_has_method(target, name)) {
			error_at(node->token, "class %s has no operator%s", target->name, name);
		}

		node_t *args = new_node(ND_ARG, node->token);
		list_insert(list_end(&args->bodylist), node->right);

		char display[32];
		snprintf(display, sizeof(display), "operator%s", name);

		node->method = resolve_call(node->token, target, name, args, display);
		node->right  = (node_t *)list_front(&args->bodylist);

		ty_t *result = type_subst(target, node->method->type);
		if(!type_assignable(result, target)) {
			error_at(node->token, "operator%s returns %s, which cannot be stored in %s", name, result->name, target->name);
		}
		node->ty = target;
		return target;
	}

	if(!type_is_numeric(target) || !type_is_numeric(value)) {
		error_at(node->token, "operator %s= needs numbers, not %s and %s", operator_name(node->op), target->name, value->name);
	}
	if(is_integer_operator(node->op) && (!type_is_integer(target) || !type_is_integer(value))) {
		error_at(node->token, "operator %s= needs integers, not %s and %s", operator_name(node->op), target->name, value->name);
	}

	/* the operation happens in the common type, the result is narrowed back like Java */
	ty_t *common = promote(type_common(target, value));
	coerce(&node->right, common, "operand");
	node->ty = target;
	return target;
}

static ty_t *walk_cast(node_t *node) {
	if(!node->data_type) {
		/* implicit conversion inserted by this pass */
		return node->ty;
	}

	ty_t *from = walk_value(node->body);
	ty_t *to   = resolve_value_type(node->data_type, "cast type");

	/* classes cast up and down their hierarchy, casts down are checked when the program runs */
	bool ok = from == to ||
	          (type_is_numeric(from) && type_is_numeric(to)) ||
	          (type_is_reference(from) && to->kind == TY_INT) ||
	          (from->kind == TY_NULL && type_is_reference(to)) ||
	          (from->kind == TY_CLASS && to->kind == TY_CLASS && (type_is_subclass(from, to) || type_is_subclass(to, from)));

	if(!ok) {
		error_at(node->token, "cannot cast %s to %s", from->name, to->name);
	}

	node->ty = to;
	return to;
}

static ty_t *walk_call(node_t *node) {
	ty_t *class;

	if(node->body && node->body->type == ND_SUPER) {
		ty_t *parent = current_class->parent;
		if(!parent) {
			error_at(node->body->token, "class %s does not extend a class, it has no super", current_class->name);
		}
		if(node->token == node->body->token) {
			/* super(args) runs the parent's constructor */
			if(node != allowed_super) {
				error_at(node->token, "super(...) can only be the first statement of a constructor");
			}
			node->method = find_constructor(node->token, parent, node->args);
			node->ty     = type_builtin(TY_VOID);
			return node->ty;
		}
		/* super.name(args) calls the parent's method, without virtual dispatch */
		class = parent;
	} else if(!node->body) {
		/* foo() means this.foo() */
		class = current_class;
	} else {
		class = walk(node->body);
		if(class->kind == TY_VOID) {
			error_at(node->token, "cannot call a method on void");
		}
		if(class->kind != TY_CLASS) {
			error_at(node->token, "cannot call %s() on %s", node->token->data, class->name);
		}
		if(node->body->is_class && class->nparams > 0) {
			error_at(node->body->token, "generic class %s needs type arguments, call its methods on an object", class->name);
		}
	}

	node->method = resolve_call(node->token, class, node->token->data, node->args, node->token->data);
	node->ty     = type_subst(class, node->method->type);
	return node->ty;
}

/* a constant used in an expression becomes its literal */
static void use_constant(node_t *node, ty_constant_t *constant) {
	node->type     = constant->type->kind == TY_FLOAT ? ND_FLOAT : constant->type->kind == TY_CHAR ? ND_CHAR : ND_NUMBER;
	node->value    = constant->value;
	node->fvalue   = constant->fvalue;
	node->ty       = constant->type;
	node->is_class = false;
}

static ty_t *walk(node_t *node) {
	switch(node->type) {
		case ND_NUMBER: {
			node->ty = type_builtin(TY_INT);
		}
		break;
		case ND_FLOAT: {
			node->ty = type_builtin(TY_FLOAT);
		}
		break;
		case ND_CHAR: {
			node->ty = type_builtin(TY_CHAR);
		}
		break;
		case ND_STRING: {
			node->ty = type_array_of(type_builtin(TY_CHAR));
		}
		break;
		case ND_NULL: {
			node->ty = type_builtin(TY_NULL);
		}
		break;
		case ND_VARIABLE: {
			var_t *var = varscope_get(node->token->data);
			if(var) {
				node->offset = var->offset;
				node->ty     = var->type;
				break;
			}

			/* a constant of this class */
			ty_constant_t *constant = current_class ? type_get_constant(current_class, node->token->data) : NULL;
			if(constant) {
				use_constant(node, constant);
				break;
			}

			/* a class name, as in Console.write() */
			ty_t *class = type_get(node->token->data);
			if(class && class->kind == TY_CLASS) {
				node->is_class = true;
				node->ty       = class;
				break;
			}

			if(current_class && type_get_variable(current_class, node->token->data)) {
				error_at(node->token, "undefined variable %s (fields are accessed with this.%s)", node->token->data, node->token->data);
			}
			ty_variable_t *field = current_class ? type_get_static(current_class, node->token->data) : NULL;
			if(field) {
				error_at(node->token, "undefined variable %s (static fields are accessed with %s.%s)", node->token->data, field->owner->name, node->token->data);
			}
			error_at(node->token, "undefined variable %s", node->token->data);
		}
		break;
		case ND_ASSIGN: {
			ty_t *target = walk_value(node->left);
			check_lvalue(node->left);
			walk_value(node->right);
			coerce(&node->right, target, "assignment");
			node->ty = target;
		}
		break;
		case ND_COMPOUND: {
			walk_compound(node);
		}
		break;
		case ND_TERNARY: {
			check_condition(node->condition);
			ty_t *left   = walk_value(node->left);
			ty_t *right  = walk_value(node->right);
			ty_t *common = type_common(left, right);
			if(!common) {
				error_at(node->token, "the branches of ?: have incompatible types %s and %s", left->name, right->name);
			}
			if(common->kind == TY_NULL) {
				error_at(node->token, "both branches of ?: are null");
			}
			coerce(&node->left, common, "?: branch");
			coerce(&node->right, common, "?: branch");
			node->ty = common;
		}
		break;
		case ND_OR:
		case ND_AND: {
			check_condition(node->left);
			check_condition(node->right);
			node->ty = type_builtin(TY_INT);
		}
		break;
		case ND_EQ:
		case ND_NE:
		case ND_LT:
		case ND_LE:
		case ND_GT:
		case ND_GE: {
			walk_comparison(node);
		}
		break;
		case ND_ADD:
		case ND_SUB:
		case ND_MUL:
		case ND_DIV:
		case ND_MOD:
		case ND_BITAND:
		case ND_BITOR:
		case ND_BITXOR:
		case ND_SHL:
		case ND_SHR: {
			walk_binary_arithmetic(node);
		}
		break;
		case ND_NEG: {
			ty_t *ty = walk_value(node->body);
			if(!type_is_numeric(ty)) {
				error_at(node->token, "operator - needs a number, not %s", ty->name);
			}
			coerce(&node->body, promote(ty), "operand");
			node->ty = promote(ty);
		}
		break;
		case ND_BITNOT: {
			ty_t *ty = walk_value(node->body);
			if(!type_is_integer(ty)) {
				error_at(node->token, "operator ~ needs an integer, not %s", ty->name);
			}
			coerce(&node->body, type_builtin(TY_INT), "operand");
			node->ty = type_builtin(TY_INT);
		}
		break;
		case ND_NOT: {
			check_condition(node->body);
			node->ty = type_builtin(TY_INT);
		}
		break;
		case ND_CAST: {
			walk_cast(node);
		}
		break;
		case ND_MEMBER: {
			ty_t *ty = walk(node->body);

			if(node->body->is_class) {
				ty_constant_t *constant = type_get_constant(ty, node->token->data);
				if(constant) {
					use_constant(node, constant);
					break;
				}
				ty_variable_t *field = type_get_static(ty, node->token->data);
				if(!field) {
					error_at(node->token, "class %s has no constant or static field %s (fields need an object)", ty->name, node->token->data);
				}
				node->is_static = true;
				node->offset    = field->offset;
				node->ty        = field->type;
				break;
			}

			if(ty->kind == TY_ARRAY) {
				if(strcmp(node->token->data, "count") != 0) {
					error_at(node->token, "arrays only have a count, not %s", node->token->data);
				}
				node->ty = type_builtin(TY_INT);
				break;
			}

			if(ty->kind != TY_CLASS) {
				error_at(node->token, "%s has no field %s", ty->name, node->token->data);
			}

			ty_variable_t *field = type_get_variable(ty, node->token->data);
			if(!field) {
				ty_variable_t *other = type_get_static(ty, node->token->data);
				if(other) {
					error_at(node->token, "%s is a static field, it is accessed with %s.%s", node->token->data, other->owner->name, node->token->data);
				}
				error_at(node->token, "class %s has no field %s", ty->name, node->token->data);
			}

			node->offset = field->offset;
			node->ty     = type_subst(ty, field->type);
		}
		break;
		case ND_INDEX: {
			ty_t *array = walk_value(node->body);
			if(array->kind != TY_ARRAY) {
				error_at(node->token, "cannot index %s, it is not an array", array->name);
			}

			ty_t *index = walk_value(node->index);
			if(!type_is_integer(index)) {
				error_at(node->index->token, "array index must be an integer, not %s", index->name);
			}
			coerce(&node->index, type_builtin(TY_INT), "array index");

			node->ty = array->element;
		}
		break;
		case ND_CALL: {
			walk_call(node);
		}
		break;
		case ND_NEW: {
			ty_t *ty = resolve_type(node->data_type);
			if(ty->kind != TY_CLASS) {
				error_at(node->token, "cannot create a %s with new, only objects and arrays", ty->name);
			}

			node->method = find_constructor(node->token, ty, node->args);
			node->ty     = ty;
		}
		break;
		case ND_NEWARRAY: {
			node->ty = resolve_value_type(node->data_type, "array element");

			ty_t *length = walk_value(node->args);
			if(!type_is_integer(length)) {
				error_at(node->args->token, "array length must be an integer, not %s", length->name);
			}
			coerce(&node->args, type_builtin(TY_INT), "array length");
		}
		break;
		case ND_SYSCALL: {
			int argc  = chip_syscall_argc(node->value);
			int nargs = (int)list_size(&node->args->bodylist);

			if(argc < 0) {
				error_at(node->token, "unknown syscall %lld", (long long)node->value);
			}
			if(nargs != argc) {
				error_at(node->token, "syscall %lld takes %d arguments, not %d", (long long)node->value, argc, nargs);
			}

			for(list_node_t *a = list_begin(&node->args->bodylist); a != list_end(&node->args->bodylist); a = list_next(a)) {
				walk_value((node_t *)a);
			}

			node->ty = resolve_type(node->data_type);
		}
		break;
		case ND_INSTANCEOF: {
			ty_t *ty    = walk_value(node->left);
			ty_t *class = resolve_type(node->data_type);
			if(class->kind != TY_CLASS || class->generic) {
				error_at(node->data_type->token, "instanceof needs a class without type arguments, not %s", class->name);
			}
			if(ty->kind != TY_CLASS && ty->kind != TY_PARAM) {
				error_at(node->token, "instanceof needs an object, not %s", ty->name);
			}
			if(ty->kind == TY_CLASS && !type_is_subclass(ty, class) && !type_is_subclass(class, ty)) {
				error_at(node->token, "a %s is never a %s, the classes are unrelated", ty->name, class->name);
			}
			node->data_type->ty = class;
			node->ty            = type_builtin(TY_INT);
		}
		break;
		case ND_SUPER: {
			error_at(node->token, "super can only call methods, as in super.name(...) and super(...)");
		}
		break;
		default: {
			error_at(node->token, "internal error: unexpected node %d in expression", node->type);
		}
	}

	return node->ty;
}

/*
	statements
*/

static void walk_decl(node_t *node) {
	ty_t *ty = resolve_value_type(node->data_type, "variable type");

	/* the initializer is checked before the variable exists, so int x = x; is an error */
	if(node->body) {
		walk_value(node->body);
		coerce(&node->body, ty, "initializer");
	}

	if(varscope_get(node->token->data)) {
		error_at(node->token, "variable %s is already defined", node->token->data);
	}

	node->offset = varscope_add(node->token->data, ty)->offset;
	node->ty     = ty;
}

/* the body of if/while/for gets its own scope */
static void walk_scoped(node_t *node) {
	varscope_push();
	walk_stmt(node);
	varscope_pop();
}

static void walk_loop_body(node_t *node) {
	loop_depth++;
	break_depth++;
	walk_scoped(node);
	break_depth--;
	loop_depth--;
}

/* case labels are integer constants, written as literals or constant names */
static int64_t case_value(node_t *node) {
	ty_t *ty = walk_value(node);
	if((node->type != ND_NUMBER && node->type != ND_CHAR) || !type_is_integer(ty)) {
		error_at(node->token, "case label must be an integer constant");
	}
	return node->value;
}

static void walk_switch(node_t *node) {
	ty_t *ty = walk_value(node->condition);
	if(!type_is_integer(ty)) {
		error_at(node->condition->token, "switch needs an integer, not %s", ty->name);
	}
	coerce(&node->condition, type_builtin(TY_INT), "switch");

	bool has_default = false;

	for(list_node_t *c = list_begin(&node->bodylist); c != list_end(&node->bodylist); c = list_next(c)) {
		node_t *label = (node_t *)c;

		if(list_empty(&label->args->bodylist)) {
			if(has_default) {
				error_at(label->token, "switch has more than one default");
			}
			has_default = true;
		}

		for(list_node_t *v = list_begin(&label->args->bodylist); v != list_end(&label->args->bodylist); v = list_next(v)) {
			int64_t value = case_value((node_t *)v);

			/* a value may appear only once in the whole switch */
			for(list_node_t *o = list_begin(&node->bodylist); o != c->next; o = list_next(o)) {
				for(list_node_t *w = list_begin(&((node_t *)o)->args->bodylist); w != list_end(&((node_t *)o)->args->bodylist) && w != v; w = list_next(w)) {
					if(((node_t *)w)->value == value) {
						error_at(((node_t *)v)->token, "duplicate case value %lld", (long long)value);
					}
				}
			}
		}

		break_depth++;
		walk_scoped(label->body);
		break_depth--;
	}
}

static void walk_stmt(node_t *node) {
	switch(node->type) {
		case ND_BLOCK: {
			varscope_push();
			for(list_node_t *s = list_begin(&node->bodylist); s != list_end(&node->bodylist); s = list_next(s)) {
				walk_stmt((node_t *)s);
			}
			varscope_pop();
		}
		break;
		case ND_IF: {
			check_condition(node->condition);
			walk_scoped(node->body);
			if(node->alternate) {
				walk_scoped(node->alternate);
			}
		}
		break;
		case ND_WHILE:
		case ND_DO: {
			check_condition(node->condition);
			walk_loop_body(node->body);
		}
		break;
		case ND_FOR: {
			varscope_push();
			if(node->init) {
				walk_stmt(node->init);
			}
			if(node->condition) {
				check_condition(node->condition);
			}
			if(node->increment) {
				walk(node->increment);
			}
			walk_loop_body(node->body);
			varscope_pop();
		}
		break;
		case ND_SWITCH: {
			walk_switch(node);
		}
		break;
		case ND_BREAK: {
			if(break_depth == 0) {
				error_at(node->token, "break outside of a loop or switch");
			}
		}
		break;
		case ND_CONTINUE: {
			if(loop_depth == 0) {
				error_at(node->token, "continue outside of a loop");
			}
		}
		break;
		case ND_RETURN: {
			ty_t *expected = current_method->type;
			if(!node->body) {
				if(expected->kind != TY_VOID) {
					error_at(node->token, "method %s must return a value of type %s", current_method->signature, expected->name);
				}
				break;
			}
			if(expected->kind == TY_VOID) {
				error_at(node->token, "method %s returns void, it cannot return a value", current_method->signature);
			}
			walk_value(node->body);
			coerce(&node->body, expected, "return value");
		}
		break;
		case ND_DECL: {
			walk_decl(node);
		}
		break;
		case ND_EXPR: {
			walk(node->body);
			if(node->body->is_class) {
				error_at(node->body->token, "%s is a class, not a value", node->body->token->data);
			}
		}
		break;
		default: {
			error_at(node->token, "internal error: unexpected node %d in statement", node->type);
		}
	}
}

/*
	declarations
*/

/* numbers a class and then the classes that extend it, depth first */
static void number_class(node_t *program, ty_t *class) {
	class->id = nclasses;
	classes[nclasses++] = class;
	for(list_node_t *c = list_begin(&program->bodylist); c != list_end(&program->bodylist); c = list_next(c)) {
		ty_t *subclass = ((node_t *)c)->ty;
		if(subclass->parent == class) {
			number_class(program, subclass);
		}
	}
	class->last = nclasses - 1;
}

static void declare_classes(node_t *program) {
	int count = 0;

	for(list_node_t *c = list_begin(&program->bodylist); c != list_end(&program->bodylist); c = list_next(c)) {
		node_t *class = (node_t *)c;
		ty_t   *existing = type_get(class->token->data);

		if(existing && existing->kind != TY_CLASS) {
			error_at(class->token, "%s is a built-in type, it cannot be a class name", class->token->data);
		}
		if(existing) {
			error_at(class->token, "class %s is already defined at %s:%d", class->token->data, existing->token->file, existing->token->line);
		}

		class->ty = type_insert_class(class->token->data, class->token);
		class->ty->decl = class;
		count++;

		for(list_node_t *p = list_begin(&class->args->bodylist); p != list_end(&class->args->bodylist); p = list_next(p)) {
			token_t *param = ((node_t *)p)->token;
			for(int i = 0; i < class->ty->nparams; i++) {
				if(strcmp(class->ty->params[i]->name, param->data) == 0) {
					error_at(param, "type parameter %s is already defined", param->data);
				}
			}
			if(type_get(param->data)) {
				error_at(param, "type parameter %s has the name of a type", param->data);
			}
			type_insert_param(class->ty, param->data);
		}
	}

	/* class A extends B */
	for(list_node_t *c = list_begin(&program->bodylist); c != list_end(&program->bodylist); c = list_next(c)) {
		node_t *class = (node_t *)c;
		if(!class->data_type) {
			continue;
		}
		if(class->ty->nparams > 0) {
			error_at(class->token, "generic class %s cannot extend a class", class->ty->name);
		}
		ty_t *parent = resolve_type(class->data_type);
		if(parent->kind != TY_CLASS) {
			error_at(class->data_type->token, "class %s can only extend a class, not %s", class->ty->name, parent->name);
		}
		if(parent->generic || parent->nparams > 0) {
			error_at(class->data_type->token, "class %s cannot extend the generic class %s", class->ty->name, parent->name);
		}
		class->ty->parent = parent;
	}
	for(list_node_t *c = list_begin(&program->bodylist); c != list_end(&program->bodylist); c = list_next(c)) {
		node_t *class = (node_t *)c;
		int     steps = 0;
		for(ty_t *ancestor = class->ty->parent; ancestor && steps < count; ancestor = ancestor->parent, steps++) {
			if(ancestor == class->ty) {
				error_at(class->token, "class %s extends itself", class->ty->name);
			}
		}
	}

	classes = xmalloc(sizeof(ty_t *) * (count + 1));
	for(list_node_t *c = list_begin(&program->bodylist); c != list_end(&program->bodylist); c = list_next(c)) {
		ty_t *class = ((node_t *)c)->ty;
		if(!class->parent) {
			number_class(program, class);
		}
	}
}

/* const int NAME = 5; the value must be a literal of the constant's type */
static void declare_constant(ty_t *class, node_t *member) {
	ty_t   *ty    = resolve_type(member->data_type);
	node_t *value = member->body;

	if(ty->kind != TY_INT && ty->kind != TY_CHAR && ty->kind != TY_FLOAT) {
		error_at(member->data_type->token, "constants must be int, char or float, not %s", ty->name);
	}
	if(value->type != ND_NUMBER && value->type != ND_CHAR && value->type != ND_FLOAT) {
		error_at(value->token, "the value of a constant must be a literal");
	}

	walk_value(value);
	coerce(&member->body, ty, "constant");
	if(member->body != value) {
		/* widened: int to float, char to int */
		if(ty->kind == TY_FLOAT && value->type != ND_FLOAT) {
			value->fvalue = (double)value->value;
		}
	}

	if(type_get_constant(class, member->token->data) || type_get_variable(class, member->token->data) || type_get_static(class, member->token->data)) {
		error_at(member->token, "%s is already defined in class %s", member->token->data, class->name);
	}

	type_insert_constant(class, member->token->data, ty, value->value, value->fvalue, member->token);
}

/* parents before the classes that extend them, which add their fields after the inherited ones */
static void declare_members(void) {
	for(int c = 0; c < nclasses; c++) {
		ty_t   *class_ty = classes[c];
		node_t *class    = class_ty->decl;

		current_class     = class_ty;
		class_ty->nfields = class_ty->parent ? class_ty->parent->nfields : 0;

		for(list_node_t *m = list_begin(&class->bodylist); m != list_end(&class->bodylist); m = list_next(m)) {
			node_t *member = (node_t *)m;

			if(member->type == ND_CONST) {
				declare_constant(class_ty, member);
				continue;
			}

			if(member->type == ND_FIELD) {
				ty_t          *ty       = resolve_value_type(member->data_type, "field type");
				ty_variable_t *existing = type_get_variable(class_ty, member->token->data);
				if(!existing) {
					existing = type_get_static(class_ty, member->token->data);
				}
				if(existing || type_get_constant(class_ty, member->token->data)) {
					error_at(member->token, "field %s is already defined in class %s", member->token->data, existing ? existing->owner->name : class_ty->name);
				}
				if(member->is_static) {
					if(class_ty->nparams > 0) {
						error_at(member->token, "generic class %s cannot have static fields", class_ty->name);
					}
					if(nstatics >= CHIP_MAX_STATICS) {
						error_at(member->token, "the program has too many static fields");
					}
					type_insert_static(class_ty, member->token->data, ty, nstatics++);
					continue;
				}
				if(class_ty->nfields >= CHIP_MAX_FIELDS) {
					error_at(member->token, "class %s has too many fields", class_ty->name);
				}
				type_insert_variable(class_ty, member->token->data, ty);
				continue;
			}

			/* ND_METHOD */
			int     nparams = (int)list_size(&member->args->bodylist);
			ty_t  **params  = xmalloc(sizeof(ty_t *) * (nparams + 1));
			int     i       = 0;

			for(list_node_t *p = list_begin(&member->args->bodylist); p != list_end(&member->args->bodylist); p = list_next(p)) {
				params[i++] = resolve_value_type(((node_t *)p)->data_type, "parameter type");
			}

			ty_t *ret = resolve_type(member->data_type);

			if(strcmp(member->token->data, "constructor") == 0 && ret->kind != TY_VOID) {
				error_at(member->token, "constructor must return void");
			}

			ty_method_t *existing = type_find_exact(class_ty, member->token->data, params, nparams);
			if(existing) {
				error_at(member->token, "method %s is already defined at %s:%d", existing->signature, existing->token->file, existing->token->line);
			}

			member->method       = type_insert_method(class_ty, member->token->data, params, nparams, ret, member->token);
			member->method->decl = member;
		}
	}
}

/*
	Virtual slots: a method that a subclass overrides gets the next slot of
	its class's vtable and the methods overriding it share the slot. Other
	methods are called directly.
*/
static bool overridden_below(ty_t *class, ty_method_t *method) {
	for(int d = class->id + 1; d <= class->last; d++) {
		if(type_find_exact(classes[d], method->name, method->params, method->nparams)) {
			return true;
		}
	}
	return false;
}

static void assign_virtual_slots(void) {
	for(int c = 0; c < nclasses; c++) {
		ty_t *class = classes[c];
		class->vsize = class->parent ? class->parent->vsize : 0;

		for(list_node_t *m = list_begin(&class->methods); m != list_end(&class->methods); m = list_next(m)) {
			ty_method_t *method = (ty_method_t *)m;
			ty_method_t *base   = NULL;

			if(strcmp(method->name, "constructor") == 0) {
				continue;
			}
			for(ty_t *ancestor = class->parent; ancestor && !base; ancestor = ancestor->parent) {
				base = type_find_exact(ancestor, method->name, method->params, method->nparams);
			}
			if(base) {
				if(base->type != method->type) {
					error_at(method->token, "%s overrides %s, it must return %s", method->signature, base->signature, base->type->name);
				}
				method->vslot = base->vslot;
			} else if(overridden_below(class, method)) {
				method->vslot = class->vsize++;
			}
		}
	}
}

static void check_method(ty_t *class, node_t *node) {
	ty_method_t *method = node->method;

	current_class  = class;
	current_method = method;
	loop_depth     = 0;
	break_depth    = 0;

	varscope_reset();
	varscope_push();
	varscope_add("this", class);

	/* a constructor first runs the parent's: the super(...) it starts with, or the one without parameters */
	allowed_super = NULL;
	if(strcmp(method->name, "constructor") == 0 && class->parent) {
		node_t *first = list_empty(&node->body->bodylist) ? NULL : (node_t *)list_front(&node->body->bodylist);
		if(first && first->type == ND_EXPR && first->body->type == ND_CALL && first->body->body &&
		   first->body->body->type == ND_SUPER && first->body->token == first->body->body->token) {
			allowed_super = first->body;
		} else {
			method->super_call = default_constructor(class->parent, node->token);
		}
	}

	for(list_node_t *p = list_begin(&node->args->bodylist); p != list_end(&node->args->bodylist); p = list_next(p)) {
		node_t *param = (node_t *)p;
		if(varscope_get(param->token->data)) {
			error_at(param->token, "parameter %s is already defined", param->token->data);
		}
		param->offset = varscope_add(param->token->data, resolve_type(param->data_type))->offset;
	}

	walk_stmt(node->body);

	varscope_pop();

	method->nlocals = varscope_max();
	if(method->nlocals > CHIP_MAX_LOCALS) {
		error_at(node->token, "method %s has too many local variables", method->signature);
	}
}

ty_method_t *semantic(node_t *program) {
	type_init();

	declare_classes(program);
	declare_members();
	assign_virtual_slots();

	for(list_node_t *c = list_begin(&program->bodylist); c != list_end(&program->bodylist); c = list_next(c)) {
		node_t *class = (node_t *)c;
		for(list_node_t *m = list_begin(&class->bodylist); m != list_end(&class->bodylist); m = list_next(m)) {
			if(((node_t *)m)->type == ND_METHOD) {
				check_method(class->ty, (node_t *)m);
			}
		}
	}

	ty_t *main_class = type_get("Main");
	if(!main_class || main_class->kind != TY_CLASS) {
		chip_error(NULL, 0, "the program needs a class Main with a method main() : void");
	}

	ty_method_t *entry = type_find_exact(main_class, "main", NULL, 0);
	if(!entry) {
		error_at(main_class->token, "class Main needs a method main() : void");
	}
	if(entry->type->kind != TY_VOID) {
		error_at(entry->token, "main() must return void");
	}

	return entry;
}

ty_t **semantic_classes(int *count) {
	*count = nclasses;
	return classes;
}

int semantic_nstatics(void) {
	return nstatics;
}
