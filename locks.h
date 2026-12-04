#include <pthread.h>
#include <unistd.h>

#ifndef _LOCKS_H
#define _LOCKS_H

struct mutex {
    pthread_mutex_t mutex;
};

struct rwmutex {
    pthread_mutex_t lock;
    pthread_cond_t readers_cv;
    pthread_cond_t writers_cv;
    usnigned int readers;
    unsigned int writers;
    unsigned int writing;
};

// Simple lock interface.
void mutex_init(struct mutex *lock);
void mutex_lock(struct mutex *lock);
void mutex_unlock(struct mutex *lock);
void mutex_destroy(struct mutex *lock);

// Read-write lock interface.
void rwmutex_init(struct rwmutex *rwlock);
void rwmutex_read_lock(struct rwmutex *rwlock);
void rwmutex_write_lock(struct rwmutex *rwlock);
void rwmutex_read_unlock(struct rwmutex *rwlock);
void rwmutex_write_unlock(struct rwmutex *rwlock);
void rwmutex_destroy(struct rwmutex *rwlock);

#endif
