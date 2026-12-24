#ifndef LIST_H
#define LIST_H

#include <stddef.h>

typedef struct list_node_t {
   struct list_node_t * next;
   struct list_node_t * previous;
} list_node_t;

typedef struct list_t {
   list_node_t sentinel;
} list_t;

void                 list_clear (list_t *);

list_node_t            *list_insert (list_node_t *, void *);
void *               list_remove (list_node_t *);
list_node_t            *list_move (list_node_t *, void *, void *);

size_t               list_size (list_t *);

#define              list_begin(list) ((list) -> sentinel.next)
#define              list_end(list) (& (list) -> sentinel)

#define              list_empty(list) (list_begin (list) == list_end (list))

#define              list_next(iterator) ((iterator) -> next)
#define              list_previous(iterator) ((iterator) -> previous)

#define              list_front(list) ((void *) (list) -> sentinel.next)
#define              list_back(list) ((void *) (list) -> sentinel.previous)

#endif