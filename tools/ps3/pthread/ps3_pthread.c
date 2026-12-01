/* POSIX threads for the PS3 PPU over PSL1GHT's lv2 kernel calls.
 *
 * newlib (ps3toolchain) ships <pthread.h> but no implementation, so GCC's libstdc++ is
 * built with the "single" thread model and has no std::thread or std::mutex. This file
 * implements the subset that libstdc++'s gthr-posix layer and ordinary C++17 code use;
 * tools/ps3/build_threads_wsl.sh installs it as libpthread.a and rebuilds GCC with
 * --enable-threads=posix. Link it whole-archive (-Wl,--whole-archive -lpthread
 * -Wl,--no-whole-archive): libstdc++ refers to these functions through weak symbols,
 * which never pull members out of a static library on their own.
 *
 * Handles are newlib's 32-bit types: pthread_mutex_t / pthread_cond_t hold the lv2
 * object id, and the static initialisers (0xFFFFFFFF) are turned into real objects on
 * first use. An lv2 condition variable is tied to one mutex at creation, so it is
 * created on the first wait with the mutex passed there. */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <ppu-lv2.h> /* LV2_SYSCALL, used by the sys/ headers below */
#include <lv2/thread.h>
#include <sys/cond.h>
#include <sys/mutex.h>
#include <sys/thread.h>

#define UNSET 0xFFFFFFFFu
#define LV2_ETIMEDOUT 0x8001000Bu
#define LV2_EBUSY 0x8001000Au
#define DEFAULT_STACK (512u * 1024u)
#define THREAD_PRIORITY 1001
#define MAX_KEYS 64
#define MAX_THREADS 128

/* ------------------------------------------------------------------ clocks */
/* newlib declares clock_gettime but the PS3 C library has no implementation. */
#include <lv2/systime.h>
#include <sys/systime.h>

int clock_gettime(clockid_t clock, struct timespec* tp)
{
    if (!tp) return EINVAL;
#ifdef CLOCK_MONOTONIC
    if (clock == CLOCK_MONOTONIC) {
        const s64 us = sysGetSystemTime(); /* microseconds since boot */
        tp->tv_sec = (time_t)(us / 1000000);
        tp->tv_nsec = (long)(us % 1000000) * 1000;
        return 0;
    }
#endif
    (void)clock;
    u64 sec = 0, nsec = 0;
    sysGetCurrentTime(&sec, &nsec);
    tp->tv_sec = (time_t)sec;
    tp->tv_nsec = (long)nsec;
    return 0;
}

int clock_getres(clockid_t clock, struct timespec* res)
{
    (void)clock;
    if (res) {
        res->tv_sec = 0;
        res->tv_nsec = 1000;
    }
    return 0;
}

/* ------------------------------------------------------------------ helpers */
static uint32_t cas32(volatile uint32_t* target, uint32_t expected, uint32_t desired)
{
    __atomic_compare_exchange_n(target, &expected, desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected; /* the value seen before the exchange */
}

static int lv2_error(s32 result)
{
    if (result == 0) return 0;
    if ((uint32_t)result == LV2_ETIMEDOUT) return ETIMEDOUT;
    if ((uint32_t)result == LV2_EBUSY) return EBUSY;
    return EINVAL;
}

/* Microseconds from now until an absolute CLOCK_REALTIME deadline (0 = already due,
 * lv2 treats a zero timeout as "wait forever", so callers map 0 to 1). */
static u64 until(const struct timespec* deadline)
{
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    int64_t us = (int64_t)(deadline->tv_sec - now.tv_sec) * 1000000 + (deadline->tv_nsec - now.tv_nsec) / 1000;
    return us > 0 ? (u64)us : 1;
}

/* ------------------------------------------------------------------ mutexes */
static int create_mutex(sys_mutex_t* id, int recursive)
{
    sys_mutex_attr_t attr;
    memset(&attr, 0, sizeof(attr));
    attr.attr_protocol = SYS_MUTEX_PROTOCOL_PRIO;
    attr.attr_recursive = recursive ? SYS_MUTEX_ATTR_RECURSIVE : SYS_MUTEX_ATTR_NOT_RECURSIVE;
    attr.attr_pshared = SYS_MUTEX_ATTR_NOT_PSHARED;
    attr.attr_adaptive = SYS_MUTEX_ATTR_NOT_ADAPTIVE;
    memcpy(attr.name, "hp2mtx", 7);
    return lv2_error(sysMutexCreate(id, &attr));
}

static int resolve_mutex(pthread_mutex_t* mutex, sys_mutex_t* id)
{
    uint32_t current = __atomic_load_n(mutex, __ATOMIC_ACQUIRE);
    if (current != UNSET) {
        *id = current;
        return 0;
    }
    sys_mutex_t created;
    const int error = create_mutex(&created, 0);
    if (error) return error;
    const uint32_t seen = cas32((volatile uint32_t*)mutex, UNSET, created);
    if (seen != UNSET) { /* another thread won the race */
        sysMutexDestroy(created);
        *id = seen;
    } else {
        *id = created;
    }
    return 0;
}

int pthread_mutexattr_init(pthread_mutexattr_t* attr)
{
    memset(attr, 0, sizeof(*attr));
    attr->is_initialized = 1;
    return 0;
}
int pthread_mutexattr_destroy(pthread_mutexattr_t* attr) { attr->is_initialized = 0; return 0; }
int pthread_mutexattr_settype(pthread_mutexattr_t* attr, int type)
{
    attr->recursive = type == PTHREAD_MUTEX_RECURSIVE;
#if defined(_UNIX98_THREAD_MUTEX_ATTRIBUTES)
    attr->type = type;
#endif
    return 0;
}
int pthread_mutexattr_gettype(const pthread_mutexattr_t* attr, int* type)
{
    *type = attr->recursive ? PTHREAD_MUTEX_RECURSIVE : PTHREAD_MUTEX_NORMAL;
    return 0;
}

int pthread_mutex_init(pthread_mutex_t* mutex, const pthread_mutexattr_t* attr)
{
    sys_mutex_t id;
    const int error = create_mutex(&id, attr && attr->recursive);
    if (!error) *mutex = id;
    return error;
}

int pthread_mutex_destroy(pthread_mutex_t* mutex)
{
    if (*mutex != UNSET) sysMutexDestroy(*mutex);
    *mutex = UNSET;
    return 0;
}

int pthread_mutex_lock(pthread_mutex_t* mutex)
{
    sys_mutex_t id;
    const int error = resolve_mutex(mutex, &id);
    return error ? error : lv2_error(sysMutexLock(id, 0));
}

int pthread_mutex_trylock(pthread_mutex_t* mutex)
{
    sys_mutex_t id;
    const int error = resolve_mutex(mutex, &id);
    if (error) return error;
    return sysMutexTryLock(id) == 0 ? 0 : EBUSY;
}

int pthread_mutex_timedlock(pthread_mutex_t* mutex, const struct timespec* deadline)
{
    sys_mutex_t id;
    const int error = resolve_mutex(mutex, &id);
    return error ? error : lv2_error(sysMutexLock(id, until(deadline)));
}

int pthread_mutex_unlock(pthread_mutex_t* mutex)
{
    if (*mutex == UNSET) return EPERM;
    return lv2_error(sysMutexUnlock(*mutex));
}

/* ------------------------------------------------------------------ condition variables */
/* lv2 binds a condition to one mutex; remember which, keyed by the condition id. */
static struct { uint32_t cond, mutex; } g_bindings[256];
static volatile uint32_t g_bindingLock;

static void bind_condition(uint32_t cond, uint32_t mutex)
{
    while (__atomic_exchange_n(&g_bindingLock, 1, __ATOMIC_ACQUIRE)) sysThreadYield();
    for (unsigned i = 0; i < 256; ++i)
        if (!g_bindings[i].cond) { g_bindings[i].cond = cond; g_bindings[i].mutex = mutex; break; }
    __atomic_store_n(&g_bindingLock, 0, __ATOMIC_RELEASE);
}

static uint32_t bound_mutex(uint32_t cond)
{
    uint32_t mutex = UNSET;
    while (__atomic_exchange_n(&g_bindingLock, 1, __ATOMIC_ACQUIRE)) sysThreadYield();
    for (unsigned i = 0; i < 256; ++i)
        if (g_bindings[i].cond == cond) { mutex = g_bindings[i].mutex; break; }
    __atomic_store_n(&g_bindingLock, 0, __ATOMIC_RELEASE);
    return mutex;
}

static void unbind_condition(uint32_t cond)
{
    while (__atomic_exchange_n(&g_bindingLock, 1, __ATOMIC_ACQUIRE)) sysThreadYield();
    for (unsigned i = 0; i < 256; ++i)
        if (g_bindings[i].cond == cond) { g_bindings[i].cond = 0; break; }
    __atomic_store_n(&g_bindingLock, 0, __ATOMIC_RELEASE);
}

int pthread_condattr_init(pthread_condattr_t* attr) { memset(attr, 0, sizeof(*attr)); attr->is_initialized = 1; return 0; }
int pthread_condattr_destroy(pthread_condattr_t* attr) { attr->is_initialized = 0; return 0; }

int pthread_cond_init(pthread_cond_t* cond, const pthread_condattr_t* attr)
{
    (void)attr;
    *cond = UNSET; /* created on the first wait, when its mutex is known */
    return 0;
}

int pthread_cond_destroy(pthread_cond_t* cond)
{
    if (*cond != UNSET) {
        unbind_condition(*cond);
        sysCondDestroy(*cond);
    }
    *cond = UNSET;
    return 0;
}

/* Called with the mutex held, so creation cannot race with another waiter on it. */
static int resolve_condition(pthread_cond_t* cond, pthread_mutex_t* mutex, sys_cond_t* id)
{
    sys_mutex_t mutexId;
    int error = resolve_mutex(mutex, &mutexId);
    if (error) return error;
    uint32_t current = __atomic_load_n(cond, __ATOMIC_ACQUIRE);
    if (current != UNSET) {
        if (bound_mutex(current) != (uint32_t)mutexId) return EINVAL; /* lv2 cannot switch mutexes */
        *id = current;
        return 0;
    }
    sys_cond_attr_t attr;
    memset(&attr, 0, sizeof(attr));
    attr.attr_pshared = SYS_COND_ATTR_PSHARED; /* the value sysCondAttrInitialize uses */
    memcpy(attr.name, "hp2cnd", 7);
    sys_cond_t created;
    error = lv2_error(sysCondCreate(&created, mutexId, &attr));
    if (error) return error;
    bind_condition(created, mutexId);
    __atomic_store_n(cond, created, __ATOMIC_RELEASE);
    *id = created;
    return 0;
}

int pthread_cond_wait(pthread_cond_t* cond, pthread_mutex_t* mutex)
{
    sys_cond_t id;
    const int error = resolve_condition(cond, mutex, &id);
    return error ? error : lv2_error(sysCondWait(id, 0));
}

int pthread_cond_timedwait(pthread_cond_t* cond, pthread_mutex_t* mutex, const struct timespec* deadline)
{
    sys_cond_t id;
    const int error = resolve_condition(cond, mutex, &id);
    return error ? error : lv2_error(sysCondWait(id, until(deadline)));
}

/* No waiter can exist before the first wait created the object. */
int pthread_cond_signal(pthread_cond_t* cond)
{
    const uint32_t id = __atomic_load_n(cond, __ATOMIC_ACQUIRE);
    return id == UNSET ? 0 : lv2_error(sysCondSignal(id));
}

int pthread_cond_broadcast(pthread_cond_t* cond)
{
    const uint32_t id = __atomic_load_n(cond, __ATOMIC_ACQUIRE);
    return id == UNSET ? 0 : lv2_error(sysCondBroadcast(id));
}

/* ------------------------------------------------------------------ thread-specific data */
static void (*g_keyDestructors[MAX_KEYS])(void*);
static volatile uint32_t g_keyUsed[MAX_KEYS];
static struct {
    uint32_t thread;
    void* values[MAX_KEYS];
} g_threadValues[MAX_THREADS];
static volatile uint32_t g_valuesLock;

static void lock_values(void) { while (__atomic_exchange_n(&g_valuesLock, 1, __ATOMIC_ACQUIRE)) sysThreadYield(); }
static void unlock_values(void) { __atomic_store_n(&g_valuesLock, 0, __ATOMIC_RELEASE); }

pthread_t pthread_self(void)
{
    sys_ppu_thread_t id = 0;
    sysThreadGetId(&id);
    return (pthread_t)id;
}

int pthread_equal(pthread_t a, pthread_t b) { return a == b; }

static void** thread_values(int create)
{
    const uint32_t self = (uint32_t)pthread_self();
    void** found = NULL;
    lock_values();
    for (unsigned i = 0; i < MAX_THREADS && !found; ++i)
        if (g_threadValues[i].thread == self) found = g_threadValues[i].values;
    for (unsigned i = 0; i < MAX_THREADS && !found && create; ++i)
        if (!g_threadValues[i].thread) {
            g_threadValues[i].thread = self;
            memset(g_threadValues[i].values, 0, sizeof(g_threadValues[i].values));
            found = g_threadValues[i].values;
        }
    unlock_values();
    return found;
}

int pthread_key_create(pthread_key_t* key, void (*destructor)(void*))
{
    for (unsigned i = 0; i < MAX_KEYS; ++i)
        if (cas32(&g_keyUsed[i], 0, 1) == 0) {
            g_keyDestructors[i] = destructor;
            *key = i;
            return 0;
        }
    return EAGAIN;
}

/* gthr-posix detects "threads are linked in" through this name. */
int __pthread_key_create(pthread_key_t* key, void (*destructor)(void*)) { return pthread_key_create(key, destructor); }

int pthread_key_delete(pthread_key_t key)
{
    if (key >= MAX_KEYS) return EINVAL;
    lock_values();
    for (unsigned i = 0; i < MAX_THREADS; ++i) g_threadValues[i].values[key] = NULL;
    unlock_values();
    g_keyDestructors[key] = NULL;
    __atomic_store_n(&g_keyUsed[key], 0, __ATOMIC_RELEASE);
    return 0;
}

void* pthread_getspecific(pthread_key_t key)
{
    if (key >= MAX_KEYS) return NULL;
    void** values = thread_values(0);
    return values ? values[key] : NULL;
}

int pthread_setspecific(pthread_key_t key, const void* value)
{
    if (key >= MAX_KEYS) return EINVAL;
    void** values = thread_values(1);
    if (!values) return ENOMEM;
    values[key] = (void*)value;
    return 0;
}

static void run_key_destructors(void)
{
    const uint32_t self = (uint32_t)pthread_self();
    for (int pass = 0; pass < 4; ++pass) {
        int again = 0;
        for (unsigned key = 0; key < MAX_KEYS; ++key) {
            void** values = thread_values(0);
            if (!values) return;
            void* value = values[key];
            if (value && g_keyDestructors[key]) {
                values[key] = NULL;
                g_keyDestructors[key](value);
                again = 1;
            }
        }
        if (!again) break;
    }
    lock_values();
    for (unsigned i = 0; i < MAX_THREADS; ++i)
        if (g_threadValues[i].thread == self) g_threadValues[i].thread = 0;
    unlock_values();
}

/* ------------------------------------------------------------------ once */
int pthread_once(pthread_once_t* once, void (*routine)(void))
{
    /* init_executed: 0 not run, 1 running, 2 done. */
    volatile uint32_t* state = (volatile uint32_t*)&once->init_executed;
    if (__atomic_load_n(state, __ATOMIC_ACQUIRE) == 2) return 0;
    if (cas32(state, 0, 1) == 0) {
        routine();
        __atomic_store_n(state, 2, __ATOMIC_RELEASE);
        return 0;
    }
    while (__atomic_load_n(state, __ATOMIC_ACQUIRE) != 2) sysThreadYield();
    return 0;
}

/* ------------------------------------------------------------------ threads */
struct start_block {
    void* (*routine)(void*);
    void* argument;
};

static void thread_entry(void* raw)
{
    struct start_block block = *(struct start_block*)raw;
    free(raw);
    void* result = block.routine(block.argument);
    run_key_destructors();
    sysThreadExit((u64)(uintptr_t)result);
}

int pthread_attr_init(pthread_attr_t* attr)
{
    memset(attr, 0, sizeof(*attr));
    attr->is_initialized = 1;
    attr->stacksize = DEFAULT_STACK;
    attr->detachstate = PTHREAD_CREATE_JOINABLE;
    return 0;
}
int pthread_attr_destroy(pthread_attr_t* attr) { attr->is_initialized = 0; return 0; }
int pthread_attr_setstacksize(pthread_attr_t* attr, size_t size) { attr->stacksize = (int)size; return 0; }
int pthread_attr_getstacksize(const pthread_attr_t* attr, size_t* size) { *size = (size_t)attr->stacksize; return 0; }
int pthread_attr_setdetachstate(pthread_attr_t* attr, int state) { attr->detachstate = state; return 0; }
int pthread_attr_getdetachstate(const pthread_attr_t* attr, int* state) { *state = attr->detachstate; return 0; }

int pthread_create(pthread_t* thread, const pthread_attr_t* attr, void* (*routine)(void*), void* argument)
{
    struct start_block* block = (struct start_block*)malloc(sizeof(*block));
    if (!block) return EAGAIN;
    block->routine = routine;
    block->argument = argument;
    const u64 stack = attr && attr->stacksize > 0 ? (u64)attr->stacksize : DEFAULT_STACK;
    const int joinable = !attr || attr->detachstate != PTHREAD_CREATE_DETACHED;
    sys_ppu_thread_t id = 0;
    char name[] = "hp2_thread";
    const s32 result = sysThreadCreate(&id, thread_entry, block, THREAD_PRIORITY, stack,
        joinable ? THREAD_JOINABLE : 0, name);
    if (result != 0) {
        free(block);
        return EAGAIN;
    }
    if (id >> 32) abort(); /* newlib's pthread_t is 32 bits; lv2 ids have always fit */
    *thread = (pthread_t)id;
    return 0;
}

int pthread_join(pthread_t thread, void** result)
{
    u64 value = 0;
    const int error = lv2_error(sysThreadJoin((sys_ppu_thread_t)thread, &value));
    if (!error && result) *result = (void*)(uintptr_t)value;
    return error;
}

int pthread_detach(pthread_t thread) { return lv2_error(sysThreadDetach((sys_ppu_thread_t)thread)); }

void pthread_exit(void* result)
{
    run_key_destructors();
    sysThreadExit((u64)(uintptr_t)result);
    for (;;) {}
}

int pthread_cancel(pthread_t thread) { (void)thread; return ENOSYS; }

int sched_yield(void)
{
    sysThreadYield();
    return 0;
}
