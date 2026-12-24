/*
 * Copyright (c) 2002-2020 Lee Salzman
 * 
 * Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files (the "Software"), to deal in the Software without restriction, including without limitation the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is furnished to do so, subject to the following conditions:
 * 
 * The above copyright notice and this permission notice shall be included in all copies or substantial portions of the Software.
 * 
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
*/

#include "list.h"
#include <stddef.h>

void list_clear(list_t *list) {
   list->sentinel.next = &list->sentinel;
   list->sentinel.previous = &list->sentinel;
}

list_node_t *list_insert(list_node_t *position, void *data) {
   list_node_t *result = (list_node_t *)data;

   result->previous = position->previous;
   result->next = position;

   result->previous->next = result;
   position->previous = result;

   return result;
}

void *list_remove(list_node_t *position) {
   position->previous->next = position->next;
   position->next->previous = position->previous;

   return position;
}

list_node_t *list_move(list_node_t *position, void *dataFirst, void *dataLast) {
   list_node_t *first = (list_node_t *)dataFirst;
   list_node_t *last = (list_node_t *)dataLast;

   first->previous->next = last->next;
   last->next->previous = first->previous;

   first->previous = position->previous;
   last->next = position;

   first->previous->next = first;
   position->previous = last;
	
   return first;
}

size_t list_size(list_t *list) {
	size_t size = 0;
	list_node_t *position;

	for(position = list_begin(list); position != list_end(list); position = list_next(position)) {
		++size;
	}

	return size;
}