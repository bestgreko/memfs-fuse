#ifndef ALOCATOR.C
#define ALOCATOR.C
#include <stddef.h>

void *pm_malloc(size_t size);
void pm_free(void *ptr);
void pm_init();

typedef union header {
    struct {
        size_t size;
        unsigned is_free;
        union header *next;
    } s;
    char stub[16] __attribute__((aligned(16)));
} header_t;

#endif