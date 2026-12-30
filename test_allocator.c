#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include "allocator.h"

#define N 500
#define THREADS 8

static const size_t sizes[] = { 1, 16, 100, 312, 512, 4096, 4112, 8192, 12288, 100000 };
#define NSIZES (sizeof(sizes) / sizeof(sizes[0]))

static int check_round(int id) {
    static __thread void *ptrs[N];
    static __thread size_t lens[N];

    for (int k = 0; k < N; k++) {
        lens[k] = sizes[k % NSIZES];
        ptrs[k] = pm_malloc(lens[k]);
        if (ptrs[k] == NULL) {
            printf("thread %d: pm_malloc(%zu) returned NULL\n", id, lens[k]);
            return 0;
        }
        memset(ptrs[k], (k + id) & 0xff, lens[k]);
    }

    for (int k = 0; k < N; k++) {
        unsigned char *p = ptrs[k];
        for (size_t b = 0; b < lens[k]; b++) {
            if (p[b] != (unsigned char)((k + id) & 0xff)) {
                printf("thread %d: block %d (size %zu) was overwritten\n", id, k, lens[k]);
                return 0;
            }
        }
    }

    for (int k = 0; k < N; k++)
        pm_free(ptrs[k]);
    return 1;
}

static void *worker(void *arg) {
    int id = (int)(long)arg;
    for (int round = 0; round < 20; round++) {
        if (!check_round(id))
            return (void *)1;
    }
    return NULL;
}

int main(void) {
    pm_init();

    if (pm_malloc(0) != NULL) { printf("pm_malloc(0) should be NULL\n"); return 1; }
    if (pm_malloc((size_t)-1) != NULL) { printf("overflow not detected\n"); return 1; }
    pm_free(NULL);

    void *a = pm_malloc(300);
    pm_free(a);
    void *b = pm_malloc(300);
    printf("reuse: %s\n", a == b ? "OK (same block came back)" : "different block");
    pm_free(b);

    pthread_t t[THREADS];
    for (long i = 0; i < THREADS; i++)
        pthread_create(&t[i], NULL, worker, (void *)i);

    int failed = 0;
    for (int i = 0; i < THREADS; i++) {
        void *res;
        pthread_join(t[i], &res);
        if (res != NULL) failed = 1;
    }

    printf(failed ? "FAILED\n" : "all checks passed\n");
    return failed;
}
