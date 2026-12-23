#ifndef DM_COMPAT_OS_LOCK_H
#define DM_COMPAT_OS_LOCK_H

#include <pthread.h>
#include <stdbool.h>

typedef pthread_mutex_t os_unfair_lock;
typedef os_unfair_lock *os_unfair_lock_t;

#define OS_UNFAIR_LOCK_INIT PTHREAD_MUTEX_INITIALIZER

static inline void os_unfair_lock_lock(os_unfair_lock_t lock) {
    pthread_mutex_lock(lock);
}

static inline bool os_unfair_lock_trylock(os_unfair_lock_t lock) {
    return pthread_mutex_trylock(lock) == 0;
}

static inline void os_unfair_lock_unlock(os_unfair_lock_t lock) {
    pthread_mutex_unlock(lock);
}

static inline void os_unfair_lock_assert_owner(const os_unfair_lock *lock) {
    (void)lock;
}

static inline void os_unfair_lock_assert_not_owner(const os_unfair_lock *lock) {
    (void)lock;
}

#endif
