#ifndef ALOCATOR_H
#define ALOCATOR_H

#include <stddef.h>

void *pm_malloc(size_t size);
void pm_free(void *ptr);
void pm_init();

#endif
