#ifndef SEMANTIC_H
#define SEMANTIC_H

#include "parse.h"

void         semantic_firstpass_class(node_t *node);
void         semantic_firstpass_method(node_t *node);

void         semantic_program(node_t *node);
void         semantic_class(node_t *node);
char        *semantic_param_signature(node_t *node);
char        *semantic_arg_signature(node_t *node);
void         semantic_param(node_t *node);
void         semantic_arg(node_t *node);
void         semantic_method(node_t *node);
void         semantic_stmt(node_t *node);
void         semantic_if(node_t *node);
void         semantic_while(node_t *node);
void         semantic_for(node_t *node);
void         semantic_return(node_t *node);
void         semantic_decl(node_t *node);
void         semantic_assign(node_t *node);
void         semantic_expr(node_t *node);

node_t        *semantic_walk_expr(node_t *node);

void         semantic(node_t *node);

#endif