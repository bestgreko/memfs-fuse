#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>
#include <pthread.h>
#include "allocator.h"

typedef union header {
    struct {
        size_t size;
        unsigned is_free;
        union header *next;
    } s;
    char stub[16] __attribute__((aligned(16)));
} header_t;

#define CHUNK_SIZE 16384u

/*
 * Allocation sizes requested by memfs on Linux/x86-64:
 *   struct filehandle                      16 B -> 16
 *   path strings (pm_strdup)             2-16 B -> 16
 *   struct node (with its rwmutex)        312 B -> 512
 *   file data, 1 block                   4096 B -> 4096
 *   struct direntry (name[PATH_MAX])     4112 B -> 8192
 *   file data, 2 blocks                  8192 B -> 8192
 * 8192 is the largest power of two that still fits in a chunk together with
 * its header; anything larger is served by its own mmap().
 */
#define NUM_CLASSES 4

static const size_t class_sizes[NUM_CLASSES] = {
    16, 512, 4096, 8192
};

static header_t *free_lists[NUM_CLASSES];
static pthread_mutex_t class_locks[NUM_CLASSES];

static size_t get_class(size_t size) {
    for (size_t i = 0; i < NUM_CLASSES; i++) {
        if (size <= class_sizes[i])
            return i;
    }
    return NUM_CLASSES;
}

/* Caller must hold class_locks[i]. */
static int refill(size_t i) {
    size_t stride = sizeof(header_t) + class_sizes[i];
    size_t count = CHUNK_SIZE / stride;

    void *memory = mmap(NULL, CHUNK_SIZE, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED)
        return 0;

    char *chunk = (char *)memory;
    for (size_t j = 0; j < count; j++) {
        header_t *h = (header_t *)(chunk + j * stride);
        h->s.size = class_sizes[i];
        h->s.is_free = 1;
        h->s.next = free_lists[i];
        free_lists[i] = h;
    }
    return 1;
}

void pm_init() {
    for (size_t i = 0; i < NUM_CLASSES; i++) {
        free_lists[i] = NULL;
        pthread_mutex_init(&class_locks[i], NULL);
    }
}

void *pm_malloc(size_t size) {
    if (size == 0)
        return NULL;

    size_t i = get_class(size);

    if (i < NUM_CLASSES) {
        pthread_mutex_lock(&class_locks[i]);
        if (free_lists[i] == NULL && !refill(i)) {
            pthread_mutex_unlock(&class_locks[i]);
            return NULL;
        }
        header_t *h = free_lists[i];
        free_lists[i] = h->s.next;
        h->s.is_free = 0;
        h->s.next = NULL;
        pthread_mutex_unlock(&class_locks[i]);
        return (void *)(h + 1);
    }

    if (size > SIZE_MAX - sizeof(header_t))
        return NULL;

    size_t total = sizeof(header_t) + size;
    void *memory = mmap(NULL, total, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED)
        return NULL;

    header_t *h = (header_t *)memory;
    h->s.size = size;
    h->s.is_free = 0;
    h->s.next = NULL;
    return (void *)(h + 1);
}

void pm_free(void *ptr) {
    if (ptr == NULL)
        return;

    header_t *h = (header_t *)ptr - 1;
    size_t i = get_class(h->s.size);

    if (i < NUM_CLASSES) {
        pthread_mutex_lock(&class_locks[i]);
        h->s.is_free = 1;
        h->s.next = free_lists[i];
        free_lists[i] = h;
        pthread_mutex_unlock(&class_locks[i]);
    } else {
        munmap(h, sizeof(header_t) + h->s.size);
    }
}
