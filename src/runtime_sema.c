/* Kernel semaphores: 32-bit IDs, counted tokens and FIFO waiters.
 * Priority-ordered semaphores are approximated by FIFO order.
 * On Windows (_WIN32): uses native SRWLOCK + CONDITION_VARIABLE (no per-wait kernel semaphore
 * create/destroy) and an O(1) ID lookup table for fast wait/poll/signal. */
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
#else
#include <pthread.h>
#endif

#define ERR(n) ((int32_t)(UINT32_C(0x80020000)|(n)))
#define SEMA_FAST_MAX 4096u

typedef struct Waiter {
    int32_t need, result;
    int done;
#ifdef _WIN32
    CONDITION_VARIABLE event;
#else
    pthread_cond_t event;
#endif
    struct Waiter *next;
} Waiter;

typedef struct Sema {
    uint32_t id, attr;
    int32_t count, initial, maximum;
    unsigned active;
    int deleted;
    Waiter *first;
    struct Sema *next;
} Sema;

#ifdef _WIN32
static SRWLOCK lock = SRWLOCK_INIT;
#define SEMA_LOCK()   AcquireSRWLockExclusive(&lock)
#define SEMA_UNLOCK() ReleaseSRWLockExclusive(&lock)
#else
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
#define SEMA_LOCK()   pthread_mutex_lock(&lock)
#define SEMA_UNLOCK() pthread_mutex_unlock(&lock)
#endif

static Sema *registry;
static Sema *fast_table[SEMA_FAST_MAX];
static uint32_t next_id = 1;
static size_t created, deleted, acquired, signaled, timed_out;

static Sema *find_ordered(uint32_t id, int reorder) {
    if (__builtin_expect(id < SEMA_FAST_MAX, 1)) {
        return fast_table[id];
    }
    static int front = -1;
    if (front < 0) { const char *e = getenv("BB_SEMA_FRONT"); front = !(e && e[0] == '0'); }
    Sema **link = &registry;
    for (Sema *s = registry; s; link = &s->next, s = s->next) {
        if (s->id != id) continue;
        if (reorder && front && link != &registry) { *link = s->next; s->next = registry; registry = s; }
        return s;
    }
    return NULL;
}
static Sema *find(uint32_t id) { return find_ordered(id, 1); }

#ifndef _WIN32
static void host_check(int e) {
    if (e) { fprintf(stderr, "STOP: semaphore host error %d\n", e); exit(21); }
}
#define WAIT_CLOCK CLOCK_MONOTONIC
static uint64_t now_ns(void) {
    struct timespec t;
    if (clock_gettime(WAIT_CLOCK, &t)) { perror("clock_gettime"); exit(1); }
    return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}
#endif

static int trace_sema_enabled(void) {
    static int enabled = -1;
    if (__builtin_expect(enabled < 0, 0)) {
        const char *e = getenv("BB_TRACE_SEMA");
        enabled = (e && e[0] != '\0');
    }
    return enabled;
}

static ABI int32_t sem_create(uint32_t *out, const char *name, uint32_t attr,
                              int32_t initial, int32_t maximum, const void *options) {
    if (!out || !name || attr > 2 || initial < 0 || maximum <= 0 || initial > maximum) return ERR(22);
    if (options) { fputs("STOP: semaphore options are not implemented\n", stderr); exit(21); }
    Sema *s = calloc(1, sizeof(*s));
    if (!s) return ERR(12);
    SEMA_LOCK();
    if (next_id == UINT32_MAX) { SEMA_UNLOCK(); free(s); return ERR(28); }
    s->id = next_id++; s->attr = attr; s->count = s->initial = initial; s->maximum = maximum;
    s->next = registry; registry = s;
    if (s->id < SEMA_FAST_MAX) fast_table[s->id] = s;
    *out = s->id; ++created;
    printf("Runtime: semaphore id=%u, attr=%u, initial=%d, max=%d\n", s->id, attr, initial, maximum);
    SEMA_UNLOCK();
    return 0;
}

static int32_t wait_count(uint32_t id, int32_t need, uint32_t *timeout, int block) {
    SEMA_LOCK();
    Sema *s = find(id);
    int32_t result = 0;
    if (!s) result = ERR(3);
    else if (need <= 0 || need > s->maximum) result = ERR(22);
    else if (s->count >= need) { s->count -= need; ++acquired; }
    else if (!block) result = ERR(16);
    else if (timeout && !*timeout) { result = ERR(60); ++timed_out; }
    else {
        if (__builtin_expect(trace_sema_enabled(), 0))
            fprintf(stderr, "Runtime: blocking wait on semaphore %u (need %d, count %d)\n", id, need, s->count);
        Waiter w = {.need = need};
#ifdef _WIN32
        InitializeConditionVariable(&w.event);
        Waiter **tail = &s->first;
        while (*tail) tail = &(*tail)->next;
        *tail = &w; ++s->active;
        uint64_t deadline = timeout ? compat_monotonic_ns() + (uint64_t)*timeout * 1000ULL : 0u;
        while (!w.done) {
            DWORD wait_ms = INFINITE;
            if (timeout) {
                uint64_t now = compat_monotonic_ns();
                if (now >= deadline) {
                    Waiter **p = &s->first;
                    while (*p != &w) p = &(*p)->next;
                    *p = w.next; w.result = ERR(60); w.done = 1; ++timed_out;
                    break;
                }
                uint64_t rem_ms = (deadline - now + 999999ULL) / 1000000ULL;
                wait_ms = (rem_ms > 0x7FFFFFFFULL) ? 0x7FFFFFFFUL : (DWORD)rem_ms;
            }
            if (!SleepConditionVariableSRW(&w.event, &lock, wait_ms, 0)) {
                if (GetLastError() == ERROR_TIMEOUT && !w.done && timeout && compat_monotonic_ns() >= deadline) {
                    Waiter **p = &s->first;
                    while (*p != &w) p = &(*p)->next;
                    *p = w.next; w.result = ERR(60); w.done = 1; ++timed_out;
                }
            }
        }
        result = w.result;
        if (!result) ++acquired;
        if (timeout) {
            uint64_t now = compat_monotonic_ns();
            *timeout = result ? 0 : (uint32_t)(now >= deadline ? 0 : (deadline - now) / 1000ULL);
        }
#else
        pthread_condattr_t attr;
        host_check(pthread_condattr_init(&attr));
        host_check(pthread_condattr_setclock(&attr, WAIT_CLOCK));
        host_check(pthread_cond_init(&w.event, &attr));
        host_check(pthread_condattr_destroy(&attr));
        Waiter **tail = &s->first;
        while (*tail) tail = &(*tail)->next;
        *tail = &w; ++s->active;
        uint64_t deadline = timeout ? now_ns() + (uint64_t)*timeout * 1000 : 0;
        struct timespec end = {.tv_sec = (time_t)(deadline / 1000000000), .tv_nsec = (long)(deadline % 1000000000)};
        while (!w.done) {
            int e = timeout ? pthread_cond_timedwait(&w.event, &lock, &end) : pthread_cond_wait(&w.event, &lock);
            if (e == ETIMEDOUT && !w.done) {
                Waiter **p = &s->first;
                while (*p != &w) p = &(*p)->next;
                *p = w.next; w.result = ERR(60); w.done = 1; ++timed_out;
            } else if (e != ETIMEDOUT) host_check(e);
        }
        result = w.result;
        if (!result) ++acquired;
        if (timeout) {
            uint64_t now = now_ns();
            *timeout = result ? 0 : (uint32_t)(now >= deadline ? 0 : (deadline - now) / 1000);
        }
        host_check(pthread_cond_destroy(&w.event));
#endif
        if (!--s->active && s->deleted) free(s);
    }
    SEMA_UNLOCK();
    return result;
}

static void poll_backoff(void) {
    static int backoff_enabled = -1;
    if (__builtin_expect(backoff_enabled < 0, 0)) {
        const char *env = getenv("BB_SPIN_BACKOFF");
        backoff_enabled = !(env && env[0] == '0');
    }
    if (!backoff_enabled) return;
    static _Thread_local uint64_t last_fail_ns;
    static _Thread_local uint32_t fail_streak;
#ifdef _WIN32
    uint64_t t = compat_monotonic_ns();
#else
    uint64_t t = now_ns();
#endif
    if (t - last_fail_ns < 5000u) {
        if (fail_streak < 256u) ++fail_streak;
        if (fail_streak > 64u) {
            if (fail_streak <= 96u) {
#ifdef _WIN32
                compat_yield();
#else
                sched_yield();
#endif
            } else {
#ifdef _WIN32
                compat_sleep_ns(200000u);
#else
                struct timespec ts = {0, 200000};
                nanosleep(&ts, NULL);
#endif
            }
#ifdef _WIN32
            t = compat_monotonic_ns();
#else
            t = now_ns();
#endif
        }
    } else {
        fail_streak = 0;
    }
    last_fail_ns = t;
}

static ABI int32_t sem_wait(uint32_t id, int32_t need, uint32_t *timeout) { return wait_count(id, need, timeout, 1); }
static ABI int32_t sem_poll(uint32_t id, int32_t need) {
    int32_t r = wait_count(id, need, NULL, 0);
    if (r == ERR(16)) poll_backoff();
    return r;
}

static inline void wake_waiter(Waiter *w) {
#ifdef _WIN32
    WakeConditionVariable(&w->event);
#else
    host_check(pthread_cond_signal(&w->event));
#endif
}

static ABI int32_t sem_signal(uint32_t id, int32_t count) {
    SEMA_LOCK();
    Sema *s = find(id);
    int32_t result = 0;
    if (!s) result = ERR(3);
    else if (count <= 0 || count > s->maximum - s->count) result = ERR(22);
    else {
        s->count += count; ++signaled;
        Waiter **p = &s->first;
        while (*p) {
            Waiter *w = *p;
            if (w->need > s->count) { p = &w->next; continue; }
            s->count -= w->need; *p = w->next; w->done = 1;
            wake_waiter(w);
        }
    }
    SEMA_UNLOCK();
    return result;
}

static int32_t wake_all(Sema *s, int32_t result) {
    int32_t count = 0;
    while (s->first) {
        Waiter *w = s->first; s->first = w->next;
        w->result = result; w->done = 1; ++count;
        wake_waiter(w);
    }
    return count;
}

static ABI int32_t sem_cancel(uint32_t id, int32_t count, int32_t *waiters) {
    SEMA_LOCK();
    Sema *s = find(id);
    int32_t result = 0;
    if (!s) result = ERR(3);
    else if (count > s->maximum) result = ERR(22);
    else {
        int32_t n = wake_all(s, ERR(85));
        if (waiters) *waiters = n;
        s->count = count < 0 ? s->initial : count;
    }
    SEMA_UNLOCK();
    return result;
}

static ABI int32_t sem_delete(uint32_t id) {
    SEMA_LOCK();
    Sema **p = &registry;
    while (*p && (*p)->id != id) p = &(*p)->next;
    if (!*p) { SEMA_UNLOCK(); return ERR(3); }
    Sema *s = *p; *p = s->next; s->deleted = 1; ++deleted;
    if (s->id < SEMA_FAST_MAX) fast_table[s->id] = NULL;
    wake_all(s, ERR(13));
    if (!s->active) free(s);
    SEMA_UNLOCK();
    return 0;
}

/* Read-only test/diagnostic snapshot, not exposed to guest code. */
unsigned runtime_sema_waiters(uint32_t id) {
    SEMA_LOCK();
    Sema *s = find_ordered(id, 0); unsigned n = 0;
    if (s) for (Waiter *w = s->first; w; w = w->next) ++n;
    SEMA_UNLOCK();
    return n;
}

uintptr_t runtime_sema_resolve(const char *name) {
    if (!strcmp(name, "188x57JYp0g#p#J")) return (uintptr_t)sem_create;
    if (!strcmp(name, "Zxa0VhQVTsk#p#J")) return (uintptr_t)sem_wait;
    if (!strcmp(name, "4czppHBiriw#p#J")) return (uintptr_t)sem_signal;
    if (!strcmp(name, "12wOHk8ywb0#p#J")) return (uintptr_t)sem_poll;
    if (!strcmp(name, "4DM06U2BNEY#p#J")) return (uintptr_t)sem_cancel;
    if (!strcmp(name, "R1Jvn8bSCW8#p#J")) return (uintptr_t)sem_delete;
    return 0;
}

void runtime_sema_report(void) {
    SEMA_LOCK();
    printf("Runtime: semaphores created=%zu, deleted=%zu, acquired=%zu, signals=%zu, timeouts=%zu\n",
           created, deleted, acquired, signaled, timed_out);
    SEMA_UNLOCK();
}
