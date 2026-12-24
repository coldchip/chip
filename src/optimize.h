#ifndef OPTIMIZE_H
#define OPTIMIZE_H

#include "list.h"
#include "codegen.h"

typedef struct graph_t {
	list_node_t node;
	label_t label;
	op_t *codes[8192];
	int code_count;
} graph_t;

void            optimize(op_t **codes, int code_count, label_t *labels, int label_count);
void            optimize_shortcut(op_t **codes, int code_count, label_t *labels, int label_count);
void            optimize_deadcode(op_t **codes, int code_count, label_t *labels, int label_count);
void            optimize_graph(op_t **codes, int code_count, label_t *labels, int label_count);

#endif