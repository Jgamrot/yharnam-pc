/* Opaque PS4 mutex and condition variable handles.
 * On Windows (_WIN32): native atomic fast-path + Win32 SRWLOCK/CONDITION_VARIABLE slow path
 * (zero kernel semaphore handles, zero libwinpthread overhead on uncontended locks/trylocks).
 * On POSIX: pthread-backed handles. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <immintrin.h>

typedef struct { int type; } GuestAttr;

/* state: 0 = unlocked, 1 = locked (uncontended), 2 = locked (contended / waiters present).
 * owner: Windows thread ID of holder (0 when unlocked), written only by owner before release.
 * wait_lock + wait_cv + waiters: used ONLY when contending or timing out. */
typedef struct {
    uint32_t state;
    uint32_t owner;
    uint32_t recursion;
    int type; /* 1=ERRORCHECK(default), 2=RECURSIVE, 3=NORMAL, 4=ADAPTIVE(ERRORCHECK) */
    uint32_t waiters;
    SRWLOCK wait_lock;
    CONDITION_VARIABLE wait_cv;
} GuestMutex;

typedef struct CondWaiter {
    CONDITION_VARIABLE cv;
    int signaled;
    struct CondWaiter *next;
} CondWaiter;

typedef struct {
    SRWLOCK lock;
    CondWaiter *head;
    CondWaiter *tail;
} GuestCond;

static size_t created, conds;
static SRWLOCK static_init = SRWLOCK_INIT;

static int32_t orbis_error(int e) {
    if (!e) return 0;
    unsigned code;
    switch (e) {
    case EPERM: code = 1; break;
    case ENOMEM: code = 12; break;
    case EBUSY: code = 16; break;
    case EINVAL: code = 22; break;
    case EAGAIN: code = 35; break;
    case EDEADLK: code = 11; break;
    default: fprintf(stderr, "STOP: unmapped host mutex error %d\n", e); exit(21);
    }
    return (int32_t)(UINT32_C(0x80020000) | code);
}

static int32_t timed_error(int e) {
    return e == ETIMEDOUT ? (int32_t)UINT32_C(0x8002003c) : orbis_error(e);
}

static uint64_t realtime_now_ns(void) {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    uint64_t t100 = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    const uint64_t epoch_diff = UINT64_C(116444736000000000);
    return t100 >= epoch_diff ? (t100 - epoch_diff) * 100u : 0u;
}

static ABI int32_t attr_init(GuestAttr **out) {
    if (!out) return orbis_error(EINVAL);
    GuestAttr *attr = runtime_low_alloc(sizeof(*attr));
    if (!attr) return orbis_error(ENOMEM);
    attr->type = 1;
    *out = attr;
    return 0;
}

static ABI int32_t attr_type(GuestAttr **attr, int type) {
    if (!attr || !*attr || type < 1 || type > 4) return orbis_error(EINVAL);
    (*attr)->type = type;
    return 0;
}

static ABI int32_t attr_protocol(GuestAttr **attr, int protocol) {
    if (!attr || !*attr || protocol < 0 || protocol > 2) return orbis_error(EINVAL);
    return 0;
}

static ABI int32_t attr_destroy(GuestAttr **attr) {
    if (!attr || !*attr) return orbis_error(EINVAL);
    runtime_low_free(*attr);
    *attr = NULL;
    return 0;
}

static ABI int32_t mutex_init(GuestMutex **out, GuestAttr **attr, const char *name) {
    (void)name;
    if (!out || (attr && !*attr)) return orbis_error(EINVAL);
    int type = attr ? (*attr)->type : 1;
    if (type < 1 || type > 4) return orbis_error(EINVAL);
    GuestMutex *m = runtime_low_alloc(sizeof(*m));
    if (!m) return orbis_error(ENOMEM);
    m->type = type;
    InitializeSRWLock(&m->wait_lock);
    InitializeConditionVariable(&m->wait_cv);
    *out = m;
    __atomic_fetch_add(&created, 1, __ATOMIC_RELAXED);
    return 0;
}

static int32_t ensure_mutex(GuestMutex **mutex) {
    if (!mutex) return orbis_error(EINVAL);
    uintptr_t value = __atomic_load_n((uintptr_t *)mutex, __ATOMIC_ACQUIRE);
    if (__builtin_expect(value > 2, 1)) return 0;
    if (value == 2) return orbis_error(EINVAL);
    AcquireSRWLockExclusive(&static_init);
    int32_t e = 0;
    if ((uintptr_t)*mutex < 2) {
        GuestMutex *created_mutex = NULL;
        e = mutex_init(&created_mutex, NULL, NULL);
        if (!e) __atomic_store_n(mutex, created_mutex, __ATOMIC_RELEASE);
    }
    ReleaseSRWLockExclusive(&static_init);
    return e;
}

static int native_mutex_lock_slow(GuestMutex *m, uint32_t tid, int has_deadline, uint64_t deadline_ns) {
    /* Brief user-space spin before taking wait_lock for short critical sections. */
    for (int spin = 0; spin < 32; ++spin) {
        if (__atomic_load_n(&m->state, __ATOMIC_RELAXED) == 0u) {
            uint32_t exp = 0u;
            if (__atomic_compare_exchange_n(&m->state, &exp, 1u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                __atomic_store_n(&m->owner, tid, __ATOMIC_RELAXED);
                m->recursion = 1u;
                return 0;
            }
        }
        _mm_pause();
    }

    AcquireSRWLockExclusive(&m->wait_lock);
    ++m->waiters;
    for (;;) {
        uint32_t s = __atomic_load_n(&m->state, __ATOMIC_RELAXED);
        if (s == 0u) {
            uint32_t next = (m->waiters > 1u) ? 2u : 1u;
            if (__atomic_compare_exchange_n(&m->state, &s, next, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                --m->waiters;
                __atomic_store_n(&m->owner, tid, __ATOMIC_RELAXED);
                m->recursion = 1u;
                ReleaseSRWLockExclusive(&m->wait_lock);
                return 0;
            }
            continue;
        }
        if (s == 1u) {
            if (!__atomic_compare_exchange_n(&m->state, &s, 2u, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                continue;
            }
        }
        DWORD wait_ms = INFINITE;
        if (has_deadline) {
            uint64_t now = compat_monotonic_ns();
            if (now >= deadline_ns) {
                --m->waiters;
                if (m->waiters > 0u) {
                    uint32_t st = 1u;
                    __atomic_compare_exchange_n(&m->state, &st, 2u, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
                    if (__atomic_load_n(&m->state, __ATOMIC_RELAXED) == 0u) {
                        WakeConditionVariable(&m->wait_cv);
                    }
                }
                ReleaseSRWLockExclusive(&m->wait_lock);
                return ETIMEDOUT;
            }
            uint64_t rem_ms = (deadline_ns - now + 999999ULL) / 1000000ULL;
            wait_ms = (rem_ms > 0x7FFFFFFFULL) ? 0x7FFFFFFFUL : (DWORD)rem_ms;
        }
        SleepConditionVariableSRW(&m->wait_cv, &m->wait_lock, wait_ms, 0);
    }
}

static inline int native_mutex_lock(GuestMutex *m, uint32_t tid) {
    if (m->type != 3 && __atomic_load_n(&m->owner, __ATOMIC_RELAXED) == tid) {
        if (m->type == 2) {
            ++m->recursion;
            return 0;
        }
        return EDEADLK;
    }
    uint32_t exp = 0u;
    if (__builtin_expect(__atomic_compare_exchange_n(&m->state, &exp, 1u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED), 1)) {
        __atomic_store_n(&m->owner, tid, __ATOMIC_RELAXED);
        m->recursion = 1u;
        return 0;
    }
    return native_mutex_lock_slow(m, tid, 0, 0);
}

static inline int native_mutex_unlock(GuestMutex *m, uint32_t tid) {
    if (m->type != 3) {
        if (__builtin_expect(__atomic_load_n(&m->owner, __ATOMIC_RELAXED) != tid, 0)) {
            return EPERM;
        }
        if (m->type == 2 && m->recursion > 1u) {
            --m->recursion;
            return 0;
        }
    }
    __atomic_store_n(&m->owner, 0u, __ATOMIC_RELAXED);
    m->recursion = 0u;
    uint32_t exp = 1u;
    if (__builtin_expect(__atomic_compare_exchange_n(&m->state, &exp, 0u, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED), 1)) {
        return 0;
    }
    /* Slow path: state was 2 (waiters present). */
    AcquireSRWLockExclusive(&m->wait_lock);
    __atomic_store_n(&m->state, 0u, __ATOMIC_RELEASE);
    if (m->waiters > 0u) {
        WakeConditionVariable(&m->wait_cv);
    }
    ReleaseSRWLockExclusive(&m->wait_lock);
    return 0;
}

static ABI int32_t mutex_lock(GuestMutex **mutex) {
    int32_t e = ensure_mutex(mutex);
    if (__builtin_expect(e != 0, 0)) return e;
    GuestMutex *m = __atomic_load_n(mutex, __ATOMIC_RELAXED);
    return orbis_error(native_mutex_lock(m, GetCurrentThreadId()));
}

static ABI int32_t mutex_trylock(GuestMutex **mutex) {
    int32_t e = ensure_mutex(mutex);
    if (__builtin_expect(e != 0, 0)) return e;
    GuestMutex *m = __atomic_load_n(mutex, __ATOMIC_RELAXED);
    uint32_t tid = GetCurrentThreadId();
    if (m->type == 2 && __atomic_load_n(&m->owner, __ATOMIC_RELAXED) == tid) {
        ++m->recursion;
        return 0;
    }
    if (__atomic_load_n(&m->state, __ATOMIC_RELAXED) != 0u) {
        return orbis_error(EBUSY);
    }
    uint32_t exp = 0u;
    if (__atomic_compare_exchange_n(&m->state, &exp, 1u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        __atomic_store_n(&m->owner, tid, __ATOMIC_RELAXED);
        m->recursion = 1u;
        return 0;
    }
    return orbis_error(EBUSY);
}

static ABI int32_t mutex_unlock(GuestMutex **mutex) {
    if (__builtin_expect(!mutex, 0)) return orbis_error(EINVAL);
    uintptr_t v = __atomic_load_n((uintptr_t *)mutex, __ATOMIC_ACQUIRE);
    if (__builtin_expect(v == 2, 0)) return orbis_error(EINVAL);
    if (__builtin_expect(v < 2, 0)) return orbis_error(EPERM);
    return orbis_error(native_mutex_unlock((GuestMutex *)v, GetCurrentThreadId()));
}

static ABI int32_t mutex_destroy(GuestMutex **mutex) {
    if (!mutex || (uintptr_t)*mutex == 2) return orbis_error(EINVAL);
    if ((uintptr_t)*mutex < 2) return 0;
    GuestMutex *m = *mutex;
    if (__atomic_load_n(&m->state, __ATOMIC_ACQUIRE) != 0u) {
        return orbis_error(EBUSY);
    }
    runtime_low_free(m);
    *mutex = (GuestMutex *)(uintptr_t)2;
    return 0;
}

static ABI int32_t mutex_timedlock(GuestMutex **mutex, uint32_t usec) {
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
    GuestMutex *m = __atomic_load_n(mutex, __ATOMIC_RELAXED);
    uint32_t tid = GetCurrentThreadId();
    if (m->type != 3 && __atomic_load_n(&m->owner, __ATOMIC_RELAXED) == tid) {
        if (m->type == 2) {
            ++m->recursion;
            return 0;
        }
        return orbis_error(EDEADLK);
    }
    uint32_t exp = 0u;
    if (__atomic_compare_exchange_n(&m->state, &exp, 1u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        __atomic_store_n(&m->owner, tid, __ATOMIC_RELAXED);
        m->recursion = 1u;
        return 0;
    }
    if (usec == 0u) return timed_error(ETIMEDOUT);
    uint64_t deadline = compat_monotonic_ns() + (uint64_t)usec * 1000ULL;
    return timed_error(native_mutex_lock_slow(m, tid, 1, deadline));
}

static ABI int32_t cond_init(GuestCond **out, void **attr, const char *name) {
    (void)attr;
    (void)name;
    if (!out) return orbis_error(EINVAL);
    GuestCond *c = runtime_low_alloc(sizeof(*c));
    if (!c) return orbis_error(ENOMEM);
    InitializeSRWLock(&c->lock);
    *out = c;
    __atomic_fetch_add(&conds, 1, __ATOMIC_RELAXED);
    return 0;
}

static int32_t ensure_cond(GuestCond **cond) {
    if (!cond) return orbis_error(EINVAL);
    if (__builtin_expect(__atomic_load_n((uintptr_t *)cond, __ATOMIC_ACQUIRE) >= 2, 1)) return 0;
    AcquireSRWLockExclusive(&static_init);
    int32_t e = 0;
    if ((uintptr_t)*cond < 2) {
        GuestCond *c = NULL;
        e = cond_init(&c, NULL, NULL);
        if (!e) __atomic_store_n(cond, c, __ATOMIC_RELEASE);
    }
    ReleaseSRWLockExclusive(&static_init);
    return e;
}

static ABI int32_t cond_destroy(GuestCond **cond) {
    if (!cond) return orbis_error(EINVAL);
    if ((uintptr_t)*cond < 2) return 0;
    GuestCond *c = *cond;
    AcquireSRWLockExclusive(&c->lock);
    int busy = (c->head != NULL);
    ReleaseSRWLockExclusive(&c->lock);
    if (busy) return orbis_error(EBUSY);
    runtime_low_free(c);
    *cond = NULL;
    return 0;
}

/* mode: 0 = infinite, 1 = monotonic deadline_ns, 2 = realtime deadline_ns */
static int32_t cond_wait_core(GuestCond **cond, GuestMutex **mutex, int mode, uint64_t deadline_ns) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    if (!mutex || (uintptr_t)*mutex < 3) return orbis_error(EINVAL);
    GuestCond *c = __atomic_load_n(cond, __ATOMIC_RELAXED);
    GuestMutex *m = __atomic_load_n(mutex, __ATOMIC_RELAXED);
    uint32_t tid = GetCurrentThreadId();
    if (m->type != 3 && __atomic_load_n(&m->owner, __ATOMIC_RELAXED) != tid) {
        return orbis_error(EPERM);
    }

    CondWaiter w;
    InitializeConditionVariable(&w.cv);
    w.signaled = 0;
    w.next = NULL;

    /* 1. Enqueue BEFORE unlocking m so no signal after unlock can be missed. */
    AcquireSRWLockExclusive(&c->lock);
    if (c->tail) c->tail->next = &w;
    else c->head = &w;
    c->tail = &w;
    ReleaseSRWLockExclusive(&c->lock);

    /* 2. Fully release m (preserving recursion count). */
    uint32_t saved_rec = m->recursion ? m->recursion : 1u;
    m->recursion = 1u;
    native_mutex_unlock(m, tid);

    /* 3. Wait until signaled or deadline expires. */
    int timed_out = 0;
    AcquireSRWLockExclusive(&c->lock);
    while (!w.signaled) {
        DWORD wait_ms = INFINITE;
        if (mode != 0) {
            uint64_t now = (mode == 1) ? compat_monotonic_ns() : realtime_now_ns();
            if (now >= deadline_ns) {
                timed_out = 1;
                break;
            }
            uint64_t rem_ms = (deadline_ns - now + 999999ULL) / 1000000ULL;
            wait_ms = (rem_ms > 0x7FFFFFFFULL) ? 0x7FFFFFFFUL : (DWORD)rem_ms;
        }
        if (!SleepConditionVariableSRW(&w.cv, &c->lock, wait_ms, 0)) {
            if (GetLastError() == ERROR_TIMEOUT && !w.signaled && mode != 0) {
                uint64_t now = (mode == 1) ? compat_monotonic_ns() : realtime_now_ns();
                if (now >= deadline_ns) {
                    timed_out = 1;
                    break;
                }
            }
        }
    }
    if (timed_out && !w.signaled) {
        CondWaiter **pp = &c->head;
        CondWaiter *prev = NULL;
        while (*pp && *pp != &w) {
            prev = *pp;
            pp = &(*pp)->next;
        }
        if (*pp == &w) {
            *pp = w.next;
            if (c->tail == &w) c->tail = prev;
        }
    }
    ReleaseSRWLockExclusive(&c->lock);

    /* 4. Re-acquire m and restore recursion depth. */
    native_mutex_lock(m, tid);
    m->recursion = saved_rec;
    return timed_out ? timed_error(ETIMEDOUT) : 0;
}

static ABI int32_t cond_wait(GuestCond **cond, GuestMutex **mutex) {
    return cond_wait_core(cond, mutex, 0, 0);
}

static ABI int32_t cond_timedwait(GuestCond **cond, GuestMutex **mutex, uint32_t usec) {
    uint64_t deadline = compat_monotonic_ns() + (uint64_t)usec * 1000ULL;
    return cond_wait_core(cond, mutex, 1, deadline);
}

static ABI int32_t cond_signal(GuestCond **cond) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    GuestCond *c = __atomic_load_n(cond, __ATOMIC_RELAXED);
    AcquireSRWLockExclusive(&c->lock);
    CondWaiter *w = c->head;
    if (w) {
        c->head = w->next;
        if (!c->head) c->tail = NULL;
        w->next = NULL;
        w->signaled = 1;
        WakeConditionVariable(&w->cv);
    }
    ReleaseSRWLockExclusive(&c->lock);
    return 0;
}

static ABI int32_t cond_broadcast(GuestCond **cond) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    GuestCond *c = __atomic_load_n(cond, __ATOMIC_RELAXED);
    AcquireSRWLockExclusive(&c->lock);
    CondWaiter *w = c->head;
    c->head = NULL;
    c->tail = NULL;
    while (w) {
        CondWaiter *next = w->next;
        w->next = NULL;
        w->signaled = 1;
        WakeConditionVariable(&w->cv);
        w = next;
    }
    ReleaseSRWLockExclusive(&c->lock);
    return 0;
}

typedef struct { int64_t sec, nsec; } GuestTimespec;
static ABI int32_t cond_abs_timedwait(GuestCond **cond, GuestMutex **mutex, const GuestTimespec *abs) {
    if (!abs || abs->nsec < 0 || abs->nsec >= 1000000000) return orbis_error(EINVAL);
    uint64_t deadline = (abs->sec < 0) ? 0u : (uint64_t)abs->sec * 1000000000ULL + (uint64_t)abs->nsec;
    return cond_wait_core(cond, mutex, 2, deadline);
}

void runtime_mutex_report(void) {
    printf("Runtime: mutexes created=%zu (native Win32 atomic/SRW)\n", created);
    printf("Runtime: condition variables created=%zu (native Win32 CV)\n", conds);
}

#else /* POSIX */
#include <pthread.h>
typedef struct { int type; } GuestAttr;
typedef struct { pthread_mutex_t native; } GuestMutex;
static size_t created, locks, unlocks;
static int32_t orbis_error(int e) {
    if (!e) return 0;
    unsigned code;
    switch (e) {
    case EPERM: code=1; break;
    case ENOMEM: code=12; break;
    case EBUSY: code=16; break;
    case EINVAL: code=22; break;
    case EAGAIN: code=35; break;
    case EDEADLK: code=11; break;
    default: fprintf(stderr, "STOP: unmapped host pthread error %d\n", e); exit(21);
    }
    return (int32_t)(UINT32_C(0x80020000) | code);
}
static ABI int32_t attr_init(GuestAttr **out) {
    if (!out) return orbis_error(EINVAL);
    GuestAttr *attr = runtime_low_alloc(sizeof(*attr));
    if (!attr) return orbis_error(ENOMEM);
    attr->type = 1; *out = attr; return 0;
}
static ABI int32_t attr_type(GuestAttr **attr, int type) {
    if (!attr || !*attr || type < 1 || type > 4) return orbis_error(EINVAL);
    (*attr)->type = type; return 0;
}
static ABI int32_t attr_protocol(GuestAttr **attr, int protocol) {
    if (!attr || !*attr || protocol < 0 || protocol > 2) return orbis_error(EINVAL);
    return 0;
}
static ABI int32_t attr_destroy(GuestAttr **attr) {
    if (!attr || !*attr) return orbis_error(EINVAL);
    runtime_low_free(*attr); *attr = NULL; return 0;
}
static ABI int32_t mutex_init(GuestMutex **out, GuestAttr **attr, const char *name) {
    (void)name;
    if (!out || (attr && !*attr)) return orbis_error(EINVAL);
    int type = attr ? (*attr)->type : 1;
    if (type < 1 || type > 4) return orbis_error(EINVAL);
    GuestMutex *mutex = runtime_low_alloc(sizeof(*mutex));
    if (!mutex) return orbis_error(ENOMEM);
    pthread_mutexattr_t native_attr;
    int e = pthread_mutexattr_init(&native_attr);
    if (e) { runtime_low_free(mutex); return orbis_error(e); }
    int native_type = type == 2 ? PTHREAD_MUTEX_RECURSIVE : type == 3 ? PTHREAD_MUTEX_NORMAL : PTHREAD_MUTEX_ERRORCHECK;
    e = pthread_mutexattr_settype(&native_attr, native_type);
    if (!e) e = pthread_mutex_init(&mutex->native, &native_attr);
    pthread_mutexattr_destroy(&native_attr);
    if (e) { runtime_low_free(mutex); return orbis_error(e); }
    *out = mutex; ++created; return 0;
}
static pthread_mutex_t static_init = PTHREAD_MUTEX_INITIALIZER;
static int32_t ensure_mutex(GuestMutex **mutex) {
    if (!mutex) return orbis_error(EINVAL);
    uintptr_t value = __atomic_load_n((uintptr_t *)mutex, __ATOMIC_ACQUIRE);
    if (value == 2) return orbis_error(EINVAL);
    if (value >= 2) return 0;
    pthread_mutex_lock(&static_init);
    int32_t e = 0;
    if ((uintptr_t)*mutex < 2) {
        GuestMutex *created_mutex = NULL;
        e = mutex_init(&created_mutex, NULL, NULL);
        if (!e) __atomic_store_n(mutex, created_mutex, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&static_init);
    return e;
}
static ABI int32_t mutex_lock(GuestMutex **mutex) {
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
    e = orbis_error(pthread_mutex_lock(&(*mutex)->native));
    if (!e) ++locks;
    return e;
}
static ABI int32_t mutex_trylock(GuestMutex **mutex) {
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
    e = orbis_error(pthread_mutex_trylock(&(*mutex)->native));
    if (!e) ++locks;
    return e;
}
static ABI int32_t mutex_unlock(GuestMutex **mutex) {
    if (!mutex || (uintptr_t)*mutex == 2) return orbis_error(EINVAL);
    if ((uintptr_t)*mutex < 2) return orbis_error(EPERM);
    int32_t e = orbis_error(pthread_mutex_unlock(&(*mutex)->native));
    if (!e) ++unlocks;
    return e;
}
static ABI int32_t mutex_destroy(GuestMutex **mutex) {
    if (!mutex || (uintptr_t)*mutex == 2) return orbis_error(EINVAL);
    if ((uintptr_t)*mutex < 2) return 0;
    int e = pthread_mutex_destroy(&(*mutex)->native);
    if (!e) { runtime_low_free(*mutex); *mutex = (GuestMutex *)(uintptr_t)2; }
    return orbis_error(e);
}
static int deadline_after(struct timespec *end, uint64_t usec) {
    if (clock_gettime(CLOCK_REALTIME, end)) return errno;
    uint64_t ns = (uint64_t)end->tv_nsec + (usec % 1000000) * 1000;
    end->tv_sec += (time_t)(usec / 1000000 + ns / 1000000000);
    end->tv_nsec = (long)(ns % 1000000000);
    return 0;
}
static int32_t timed_error(int e) { return e == ETIMEDOUT ? (int32_t)UINT32_C(0x8002003c) : orbis_error(e); }
static ABI int32_t mutex_timedlock(GuestMutex **mutex, uint32_t usec) {
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
    struct timespec end;
    if (deadline_after(&end, usec)) return orbis_error(EINVAL);
    e = timed_error(pthread_mutex_timedlock(&(*mutex)->native, &end));
    if (!e) ++locks;
    return e;
}
typedef struct { pthread_cond_t native; } GuestCond;
static size_t conds, waits, wakeups;
static ABI int32_t cond_init(GuestCond **out, void **attr, const char *name) {
    (void)attr; (void)name;
    if (!out) return orbis_error(EINVAL);
    GuestCond *c = runtime_low_alloc(sizeof(*c));
    if (!c) return orbis_error(ENOMEM);
    int e = pthread_cond_init(&c->native, NULL);
    if (e) { runtime_low_free(c); return orbis_error(e); }
    *out = c; ++conds; return 0;
}
static int32_t ensure_cond(GuestCond **cond) {
    if (!cond) return orbis_error(EINVAL);
    if (__atomic_load_n((uintptr_t *)cond, __ATOMIC_ACQUIRE) >= 2) return 0;
    pthread_mutex_lock(&static_init);
    int32_t e = 0;
    if ((uintptr_t)*cond < 2) {
        GuestCond *c = NULL;
        e = cond_init(&c, NULL, NULL);
        if (!e) __atomic_store_n(cond, c, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&static_init);
    return e;
}
static ABI int32_t cond_destroy(GuestCond **cond) {
    if (!cond) return orbis_error(EINVAL);
    if ((uintptr_t)*cond < 2) return 0;
    int e = pthread_cond_destroy(&(*cond)->native);
    if (!e) { runtime_low_free(*cond); *cond = NULL; }
    return orbis_error(e);
}
static ABI int32_t cond_wait(GuestCond **cond, GuestMutex **mutex) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    if (!mutex || (uintptr_t)*mutex < 3) return orbis_error(EINVAL);
    ++waits;
    return orbis_error(pthread_cond_wait(&(*cond)->native, &(*mutex)->native));
}
static int32_t cond_wait_until(GuestCond **cond, GuestMutex **mutex, const struct timespec *end) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    if (!mutex || (uintptr_t)*mutex < 3 || !end) return orbis_error(EINVAL);
    ++waits;
    return timed_error(pthread_cond_timedwait(&(*cond)->native, &(*mutex)->native, end));
}
static ABI int32_t cond_timedwait(GuestCond **cond, GuestMutex **mutex, uint32_t usec) {
    struct timespec end;
    if (deadline_after(&end, usec)) return orbis_error(EINVAL);
    return cond_wait_until(cond, mutex, &end);
}
static ABI int32_t cond_signal(GuestCond **cond) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    ++wakeups; return orbis_error(pthread_cond_signal(&(*cond)->native));
}
static ABI int32_t cond_broadcast(GuestCond **cond) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    ++wakeups; return orbis_error(pthread_cond_broadcast(&(*cond)->native));
}
typedef struct { int64_t sec, nsec; } GuestTimespec;
static ABI int32_t cond_abs_timedwait(GuestCond **cond, GuestMutex **mutex, const GuestTimespec *abs) {
    if (!abs || abs->nsec < 0 || abs->nsec >= 1000000000) return orbis_error(EINVAL);
    struct timespec end = {.tv_sec = (time_t)abs->sec, .tv_nsec = (long)abs->nsec};
    return cond_wait_until(cond, mutex, &end);
}
void runtime_mutex_report(void) {
    printf("Runtime: mutexes created=%zu, locks=%zu, unlocks=%zu\n", created, locks, unlocks);
    printf("Runtime: condition variables created=%zu, waits=%zu, wakeups=%zu\n", conds, waits, wakeups);
}
#endif

/* POSIX pthread APIs return positive guest errno values, unlike scePthread. */
static int32_t posix_result(int32_t result) { return result ? (int32_t)((uint32_t)result & 0xffff) : 0; }
static ABI int32_t posix_attr_init(GuestAttr **out) { return posix_result(attr_init(out)); }
static ABI int32_t posix_attr_type(GuestAttr **attr,int type) { return posix_result(attr_type(attr,type)); }
static ABI int32_t posix_attr_destroy(GuestAttr **attr) { return posix_result(attr_destroy(attr)); }
static ABI int32_t posix_mutex_init(GuestMutex **out,GuestAttr **attr) { return posix_result(mutex_init(out,attr,NULL)); }
static ABI int32_t posix_mutex_destroy(GuestMutex **m) { return posix_result(mutex_destroy(m)); }
static ABI int32_t posix_mutex_lock(GuestMutex **m) { return posix_result(mutex_lock(m)); }
static ABI int32_t posix_mutex_trylock(GuestMutex **m) { return posix_result(mutex_trylock(m)); }
static ABI int32_t posix_mutex_unlock(GuestMutex **m) { return posix_result(mutex_unlock(m)); }
static ABI int32_t posix_cond_init(GuestCond **c, void **a) { return posix_result(cond_init(c, a, NULL)); }
static ABI int32_t posix_cond_destroy(GuestCond **c) { return posix_result(cond_destroy(c)); }
static ABI int32_t posix_cond_wait(GuestCond **c, GuestMutex **m) { return posix_result(cond_wait(c, m)); }
static ABI int32_t posix_cond_timedwait(GuestCond **c, GuestMutex **m, const GuestTimespec *t) { return posix_result(cond_abs_timedwait(c, m, t)); }
static ABI int32_t posix_cond_signal(GuestCond **c) { return posix_result(cond_signal(c)); }
static ABI int32_t posix_cond_broadcast(GuestCond **c) { return posix_result(cond_broadcast(c)); }
uintptr_t runtime_mutex_resolve(const char *name) {
    if (!strcmp(name,"0TyVk4MSLt0#I#J")) return (uintptr_t)posix_cond_init;
    if (!strcmp(name,"RXXqi4CtF8w#I#J")) return (uintptr_t)posix_cond_destroy;
    if (!strcmp(name,"Op8TBGY5KHg#I#J")) return (uintptr_t)posix_cond_wait;
    if (!strcmp(name,"27bAgiJmOh0#I#J")) return (uintptr_t)posix_cond_timedwait;
    if (!strcmp(name,"2MOy+rUfuhQ#I#J")) return (uintptr_t)posix_cond_signal;
    if (!strcmp(name,"mkx2fVhNMsg#I#J")) return (uintptr_t)posix_cond_broadcast;
    if (!strcmp(name,"2Tb92quprl0#p#J")) return (uintptr_t)cond_init;
    if (!strcmp(name,"g+PZd2hiacg#p#J")) return (uintptr_t)cond_destroy;
    if (!strcmp(name,"WKAXJ4XBPQ4#p#J")) return (uintptr_t)cond_wait;
    if (!strcmp(name,"BmMjYxmew1w#p#J")) return (uintptr_t)cond_timedwait;
    if (!strcmp(name,"kDh-NfxgMtE#p#J")) return (uintptr_t)cond_signal;
    if (!strcmp(name,"JGgj7Uvrl+A#p#J")) return (uintptr_t)cond_broadcast;
    if (!strcmp(name,"IafI2PxcPnQ#p#J")) return (uintptr_t)mutex_timedlock;
    if (!strcmp(name,"dQHWEsJtoE4#I#J")) return (uintptr_t)posix_attr_init;
    if (!strcmp(name,"mDmgMOGVUqg#I#J")) return (uintptr_t)posix_attr_type;
    if (!strcmp(name,"HF7lK46xzjY#I#J")) return (uintptr_t)posix_attr_destroy;
    if (!strcmp(name,"ttHNfU+qDBU#I#J")) return (uintptr_t)posix_mutex_init;
    if (!strcmp(name,"ltCfaGr2JGE#I#J")) return (uintptr_t)posix_mutex_destroy;
    if (!strcmp(name,"7H0iTOciTLo#I#J")) return (uintptr_t)posix_mutex_lock;
    if (!strcmp(name,"K-jXhbt2gn4#I#J")) return (uintptr_t)posix_mutex_trylock;
    if (!strcmp(name,"2Z+PpY6CaJg#I#J")) return (uintptr_t)posix_mutex_unlock;
    if (!strcmp(name, "F8bUHwAG284#p#J")) return (uintptr_t)attr_init;
    if (!strcmp(name, "iMp8QpE+XO4#p#J")) return (uintptr_t)attr_type;
    if (!strcmp(name, "smWEktiyyG0#p#J")) return (uintptr_t)attr_destroy;
    if (!strcmp(name, "1FGvU0i9saQ#p#J")) return (uintptr_t)attr_protocol;
    if (!strcmp(name, "cmo1RIYva9o#p#J")) return (uintptr_t)mutex_init;
    if (!strcmp(name, "9UK1vLZQft4#p#J")) return (uintptr_t)mutex_lock;
    if (!strcmp(name, "upoVrzMHFeE#p#J")) return (uintptr_t)mutex_trylock;
    if (!strcmp(name, "tn3VlD0hG60#p#J")) return (uintptr_t)mutex_unlock;
    if (!strcmp(name, "2Of0f+3mhhE#p#J")) return (uintptr_t)mutex_destroy;
    return 0;
}
