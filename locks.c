#include <pthread.h>
#include "locks.h"

// Simple lock interface.
void mutex_init(struct mutex *lock) {
    pthread_mutex_init(&lock->mutex, NULL);
}

void mutex_lock(struct mutex *lock) {
    pthread_mutex_lock(&lock->mutex);
}

void mutex_unlock(struct mutex *lock) {
    pthread_mutex_unlock(&lock->mutex);
}

void mutex_destroy(struct mutex *lock) {
    pthread_mutex_destroy(&lock->mutex);
}

// Read-write lock interface.
void rwmutex_init(struct rwmutex *rwlock) {
    pthread_mutex_init(&rw->lock, NULL);
    pthread_cond_init(&rw->readers_cv, NULL);
    pthread_cond_init(&rw->writers_cv, NULL);
    rw->readers = 0;
    rw->writers = 0;
    rw->writing = 0;
}

void rwmutex_read_lock(struct rwmutex *rwlock) {
    pthread_mutex_lock(&rw->lock);
    while (rw->writing == 1 || rw->writers > 0) {
        pthread_cond_wait(&rw->readers_cv, &rw->lock);
    }
    rw->readers++;
    pthread_mutex_unlock(&rw->lock);
}

void rwmutex_write_lock(struct rwmutex *rwlock) {
    pthread_mutex_lock(&rw->lock);
    while (rw->writing == 1 || rw->readers > 0) {
        rw->writers++;
        pthread_cond_wait(&rw->writers_cv, &rw->lock);
        rw->writers--;
    }
    rw->writing = 1;
    pthread_mutex_unlock(&rw->lock);

}

void rwmutex_read_unlock(struct rwmutex *rwlock) {
    pthread_mutex_lock(&rw->lock);
    rw->readers--;
    if (rw->readers == 0) {
        pthread_cond_signal(&rw->writers_cv); // Last reader wakes up a writer
    }
    pthread_mutex_unlock(&rw->lock);
}

void rwmutex_write_unlock(struct rwmutex *rwlock) {
    pthread_mutex_lock(&rw->lock);
    rw->writing = 0;
    if (rw->writers > 0) {
        pthread_cond_signal(&rw->writers_cv); // Wake up a waiting writer
    } else {
        pthread_cond_broadcast(&rw->readers_cv); // Wake up all waiting readers
    }
    pthread_mutex_unlock(&rw->lock);

}

void rwmutex_destroy(struct rwmutex *rwlock) {
    pthread_cond_destroy(&rw->readers_cv);
    pthread_cond_destroy(&rw->writers_cv);
    pthread_mutex_destroy(&rw->lock);

}

