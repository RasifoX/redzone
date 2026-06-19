#define _GNU_SOURCE
#include "redzone.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/mman.h>

#ifdef RZ_PRELOAD
#include <dlfcn.h>
#include <stdalign.h>
#endif

#define RZ_FRONT_ZONE  16u
#define RZ_REAR_ZONE   16u
#define RZ_CANARY_BYTE 0xD3
#define RZ_POISON_BYTE 0xDF

typedef struct rz_block {
    struct rz_block *hnext;
    void *user;
    void *raw;       /* base of the libc allocation, non guarded blocks */
    void *map_base;  /* mmap base, guarded blocks */
    size_t map_len;
    size_t size;
    const char *file;
    int line;
    const void *caller;
    int guarded;
    unsigned front_len;
    unsigned rear_len;
} rz_block;

/* configuration. the *_set flags record whether the program called the matching
   rz_set_* function, so an explicit call wins over the environment switch no
   matter which runs first (init reads the environment lazily, on first alloc) */
static int g_abort_on_violation = 1;
static int g_guard_pages = 0;
static int g_quiet = 0;
static int g_abort_set = 0;
static int g_guard_set = 0;
static int g_quiet_set = 0;
static rz_violation_cb g_cb = NULL;
static void *g_cb_user = NULL;

/* live block registry, chained hash keyed by the user pointer */
static rz_block **g_buckets = NULL;
static size_t g_nbuckets = 0;
static size_t g_count = 0;

/* small ring of recently freed pointers, used to tell a double free apart
   from a free of something we never handed out */
#define RZ_FREED_CAP 256
static void *g_freed[RZ_FREED_CAP];
static size_t g_freed_n = 0;

/* recorded violations, for the non aborting query API */
static rz_violation *g_viol = NULL;
static size_t g_viol_len = 0;
static size_t g_viol_cap = 0;

static size_t g_page = 4096;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static void lock(void)   { pthread_mutex_lock(&g_lock); }
static void unlock(void) { pthread_mutex_unlock(&g_lock); }

static size_t align_up(size_t x, size_t a) { return (x + (a - 1)) & ~(a - 1); }

/* ---- system allocator -------------------------------------------------- */
/*
 * The static library talks to libc directly. The LD_PRELOAD build defines its
 * own malloc, so it has to reach the real one through dlsym(RTLD_NEXT, ...).
 * dlsym itself allocates the first time it runs, so requests that arrive before
 * the real functions are resolved are served from a fixed bootstrap buffer.
 */
#ifdef RZ_PRELOAD

alignas(16) static unsigned char g_tmp[1u << 20];
static size_t g_tmp_off = 0;

static void *tmp_alloc(size_t n) {
    size_t need = align_up(n, 16) + 16;
    if (g_tmp_off + need > sizeof g_tmp)
        return NULL;
    unsigned char *p = g_tmp + g_tmp_off;
    g_tmp_off += need;
    *(size_t *)p = n;
    return p + 16;
}
static int from_tmp(const void *p) {
    return (const unsigned char *)p >= g_tmp + 16 &&
           (const unsigned char *)p <  g_tmp + sizeof g_tmp;
}
static size_t tmp_size(const void *p) {
    return *(const size_t *)((const unsigned char *)p - 16);
}

static void *(*g_real_malloc)(size_t) = NULL;
static void  (*g_real_free)(void *) = NULL;
static void *(*g_real_calloc)(size_t, size_t) = NULL;
static void *(*g_real_realloc)(void *, size_t) = NULL;
static int g_resolving = 0;

static void resolve_reals(void) {
    if (g_real_malloc || g_resolving)
        return;
    g_resolving = 1;
    g_real_free    = (void  (*)(void *))       dlsym(RTLD_NEXT, "free");
    g_real_calloc  = (void *(*)(size_t, size_t))dlsym(RTLD_NEXT, "calloc");
    g_real_realloc = (void *(*)(void *, size_t))dlsym(RTLD_NEXT, "realloc");
    g_real_malloc  = (void *(*)(size_t))        dlsym(RTLD_NEXT, "malloc");
    g_resolving = 0;
}
static int reals_ready(void) {
    if (!g_real_malloc)
        resolve_reals();
    return g_real_malloc != NULL;
}
static void *sys_malloc(size_t n) {
    return g_real_malloc ? g_real_malloc(n) : tmp_alloc(n);
}
static void sys_free(void *p) {
    if (from_tmp(p))
        return;
    if (g_real_free)
        g_real_free(p);
}
static void *sys_calloc(size_t a, size_t b) {
    return g_real_calloc ? g_real_calloc(a, b) : tmp_alloc(a * b);
}
static void *sys_realloc(void *p, size_t n) {
    if (from_tmp(p)) {
        size_t o = tmp_size(p);
        void *q = g_real_malloc ? g_real_malloc(n) : tmp_alloc(n);
        if (q && o)
            memcpy(q, p, o < n ? o : n);
        return q;
    }
    return g_real_realloc ? g_real_realloc(p, n) : tmp_alloc(n);
}

#else /* static library: libc is right there */

static void *sys_malloc(size_t n)            { return malloc(n); }
static void  sys_free(void *p)               { free(p); }
static void *sys_calloc(size_t a, size_t b)  { return calloc(a, b); }
static void *sys_realloc(void *p, size_t n)  { return realloc(p, n); }

#endif

/* ---- registry ---------------------------------------------------------- */

static size_t ptr_hash(const void *p) {
    uint64_t x = (uint64_t)(uintptr_t)p >> 4;
    x *= 0x9E3779B97F4A7C15ull;
    x ^= x >> 29;
    return (size_t)x;
}

/* allocate the bucket table on first use; init tries this too but retries here
   in case that early allocation lost a race with an out of memory condition */
static int reg_ensure(void) {
    if (g_buckets)
        return 1;
    rz_block **bk = sys_calloc(1024, sizeof *bk);
    if (!bk)
        return 0;
    g_buckets = bk;
    g_nbuckets = 1024;
    return 1;
}

static void reg_grow(void) {
    if (g_count <= g_nbuckets)
        return;
    size_t nb = g_nbuckets * 2;
    rz_block **buf = sys_calloc(nb, sizeof *buf);
    if (!buf)
        return;
    for (size_t i = 0; i < g_nbuckets; i++) {
        rz_block *b = g_buckets[i];
        while (b) {
            rz_block *nx = b->hnext;
            size_t idx = ptr_hash(b->user) & (nb - 1);
            b->hnext = buf[idx];
            buf[idx] = b;
            b = nx;
        }
    }
    sys_free(g_buckets);
    g_buckets = buf;
    g_nbuckets = nb;
}

static void reg_insert(rz_block *b) {
    size_t idx = ptr_hash(b->user) & (g_nbuckets - 1);
    b->hnext = g_buckets[idx];
    g_buckets[idx] = b;
    g_count++;
    reg_grow();
}

static rz_block *reg_find(void *ptr) {
    if (!g_buckets)
        return NULL;
    size_t idx = ptr_hash(ptr) & (g_nbuckets - 1);
    for (rz_block *b = g_buckets[idx]; b; b = b->hnext)
        if (b->user == ptr)
            return b;
    return NULL;
}

static void reg_remove(rz_block *b) {
    size_t idx = ptr_hash(b->user) & (g_nbuckets - 1);
    rz_block **pp = &g_buckets[idx];
    while (*pp) {
        if (*pp == b) {
            *pp = b->hnext;
            g_count--;
            return;
        }
        pp = &(*pp)->hnext;
    }
}

static void freed_push(void *p) {
    g_freed[g_freed_n % RZ_FREED_CAP] = p;
    g_freed_n++;
}
static int freed_contains(void *p) {
    size_t c = g_freed_n < RZ_FREED_CAP ? g_freed_n : RZ_FREED_CAP;
    for (size_t i = 0; i < c; i++)
        if (g_freed[i] == p)
            return 1;
    return 0;
}

/* ---- violations -------------------------------------------------------- */

static const char *kind_str(rz_violation_kind k) {
    switch (k) {
    case RZ_UNDERFLOW:    return "buffer underflow (leading red zone)";
    case RZ_OVERFLOW:     return "buffer overflow (trailing red zone)";
    case RZ_DOUBLE_FREE:  return "double free";
    case RZ_INVALID_FREE: return "invalid free (unknown pointer)";
    default:              return "ok";
    }
}

static void viol_push(const rz_violation *v) {
    if (g_viol_len == g_viol_cap) {
        size_t nc = g_viol_cap ? g_viol_cap * 2 : 16;
        rz_violation *n = sys_realloc(g_viol, nc * sizeof *n);
        if (!n)
            return;
        g_viol = n;
        g_viol_cap = nc;
    }
    g_viol[g_viol_len++] = *v;
}

static rz_violation viol_from_block(const rz_block *b, rz_violation_kind k) {
    rz_violation v;
    v.kind = k;
    v.ptr = b->user;
    v.file = b->file;
    v.line = b->line;
    v.caller = b->caller;
    v.size = b->size;
    return v;
}

static void emit(const rz_violation *v) {
    if (!g_quiet) {
        if (v->file)
            fprintf(stderr, "redzone: %s, block from %s:%d, %zu byte(s), ptr %p\n",
                    kind_str(v->kind), v->file, v->line, v->size, v->ptr);
        else
            fprintf(stderr, "redzone: %s, ptr %p\n", kind_str(v->kind), v->ptr);
    }
    if (g_cb)
        g_cb(v, g_cb_user);
}

/* ---- canary checks ----------------------------------------------------- */

static int mem_is(const unsigned char *p, size_t n, unsigned char v) {
    for (size_t i = 0; i < n; i++)
        if (p[i] != v)
            return 0;
    return 1;
}
static int canary_ok_front(const rz_block *b) {
    return mem_is((unsigned char *)b->user - b->front_len, b->front_len, RZ_CANARY_BYTE);
}
static int canary_ok_rear(const rz_block *b) {
    if (b->rear_len == 0)
        return 1;
    return mem_is((unsigned char *)b->user + b->size, b->rear_len, RZ_CANARY_BYTE);
}

/* ---- init -------------------------------------------------------------- */

/* Report leaks when the program winds down. This is a destructor rather than an
   atexit hook on purpose: under LD_PRELOAD atexit would allocate through our own
   malloc, and it can be reached while libc already holds its exit lock (a program
   that registers many atexit handlers before its first allocation), which
   deadlocks. A destructor runs at finalization without any of that. */
__attribute__((destructor))
static void rz_fini(void) { rz_report_leaks(); }

static void init_once(void) {
    long ps = sysconf(_SC_PAGESIZE);
    if (ps > 0)
        g_page = (size_t)ps;

    const char *e;
    if (!g_abort_set && (e = getenv("RZ_ABORT")) != NULL) g_abort_on_violation = atoi(e) != 0;
    if (!g_guard_set && (e = getenv("RZ_GUARD")) != NULL) g_guard_pages = atoi(e) != 0;
    if (!g_quiet_set && (e = getenv("RZ_QUIET")) != NULL) g_quiet = atoi(e) != 0;

    g_nbuckets = 1024;
    g_buckets = sys_calloc(g_nbuckets, sizeof *g_buckets);
    if (!g_buckets)
        g_nbuckets = 0;
}
static void lazy_init(void) { pthread_once(&g_once, init_once); }

/* ---- allocate / free / realloc ---------------------------------------- */

static void *do_alloc(size_t size, const char *file, int line,
                      const void *caller, int guard_mode) {
#ifdef RZ_PRELOAD
    if (!reals_ready())
        return tmp_alloc(size);
#endif
    lazy_init();

    int guarded = guard_mode < 0 ? g_guard_pages : guard_mode;

    /* stop the red zone and guard page math below from wrapping past SIZE_MAX;
       a request this large has no chance of succeeding anyway */
    if (size > SIZE_MAX - RZ_FRONT_ZONE - RZ_REAR_ZONE - 2 * g_page)
        return NULL;

    rz_block *b = sys_malloc(sizeof *b);
    if (!b)
        return NULL;
    b->hnext = NULL;
    b->raw = NULL;
    b->map_base = NULL;
    b->map_len = 0;
    b->size = size;
    b->file = file;
    b->line = line;
    b->caller = caller;
    b->guarded = guarded;
    b->front_len = 0;
    b->rear_len = 0;

    if (guarded) {
        size_t asize = align_up(size, 16);
        if (asize == 0)
            asize = 16;
        size_t body = RZ_FRONT_ZONE + asize;
        size_t body_pages = (body + g_page - 1) / g_page;
        size_t map_len = body_pages * g_page + g_page;

        void *mb = mmap(NULL, map_len, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mb == MAP_FAILED) {
            sys_free(b);
            return NULL;
        }
        unsigned char *guard_start = (unsigned char *)mb + body_pages * g_page;
        unsigned char *user = guard_start - asize; /* end sits on the guard */
        size_t rear = asize - size;

        memset(user - RZ_FRONT_ZONE, RZ_CANARY_BYTE, RZ_FRONT_ZONE);
        if (rear)
            memset(user + size, RZ_CANARY_BYTE, rear);

        if (mprotect(guard_start, g_page, PROT_NONE) != 0) {
            munmap(mb, map_len);
            sys_free(b);
            return NULL;
        }
        b->map_base = mb;
        b->map_len = map_len;
        b->user = user;
        b->front_len = RZ_FRONT_ZONE;
        b->rear_len = (unsigned)rear;
    } else {
        size_t total = RZ_FRONT_ZONE + size + RZ_REAR_ZONE;
        unsigned char *raw = sys_malloc(total);
        if (!raw) {
            sys_free(b);
            return NULL;
        }
        unsigned char *user = raw + RZ_FRONT_ZONE;
        memset(raw, RZ_CANARY_BYTE, RZ_FRONT_ZONE);
        memset(user + size, RZ_CANARY_BYTE, RZ_REAR_ZONE);
        b->raw = raw;
        b->user = user;
        b->front_len = RZ_FRONT_ZONE;
        b->rear_len = RZ_REAR_ZONE;
    }

    lock();
    if (!reg_ensure()) {
        unlock();
        if (guarded)
            munmap(b->map_base, b->map_len);
        else
            sys_free(b->raw);
        sys_free(b);
        return NULL;
    }
    reg_insert(b);
    unlock();
    return b->user;
}

static void do_free(void *ptr, const char *file, int line, int strict) {
    (void)strict;
#ifdef RZ_PRELOAD
    if (from_tmp(ptr))
        return;
    if (!reals_ready())
        return;
#endif
    if (!ptr)
        return;
    lazy_init();

    rz_violation pend[2];
    int np = 0;

    lock();
    rz_block *b = reg_find(ptr);
    if (b) {
        if (!canary_ok_front(b)) pend[np++] = viol_from_block(b, RZ_UNDERFLOW);
        if (!canary_ok_rear(b))  pend[np++] = viol_from_block(b, RZ_OVERFLOW);
        for (int i = 0; i < np; i++)
            viol_push(&pend[i]);

        reg_remove(b);
        freed_push(ptr);

        int guarded = b->guarded;
        void *raw = b->raw, *mb = b->map_base;
        size_t ml = b->map_len, usz = b->size;
        unlock();

        if (guarded) {
            munmap(mb, ml);
        } else {
            memset(ptr, RZ_POISON_BYTE, usz);
            sys_free(raw);
        }
        sys_free(b);
    } else {
        rz_violation_kind k;
        if (freed_contains(ptr)) {
            k = RZ_DOUBLE_FREE;
        } else {
#ifdef RZ_PRELOAD
            if (!strict) {
                /* under LD_PRELOAD this may be a block from an allocation path
                   we do not intercept, so hand it back to libc untouched */
                unlock();
                sys_free(ptr);
                return;
            }
#endif
            k = RZ_INVALID_FREE;
        }
        rz_violation v = { k, ptr, file, line, NULL, 0 };
        pend[np++] = v;
        viol_push(&v);
        unlock();
    }

    for (int i = 0; i < np; i++)
        emit(&pend[i]);
    if (np && g_abort_on_violation)
        abort();
}

static void *do_realloc(void *ptr, size_t size, const char *file, int line,
                        const void *caller, int strict) {
    (void)strict;
#ifdef RZ_PRELOAD
    if (ptr && from_tmp(ptr)) {
        size_t o = tmp_size(ptr);
        void *n = do_alloc(size, file, line, caller, -1);
        if (n)
            memcpy(n, ptr, o < size ? o : size);
        return n;
    }
    if (!reals_ready())
        return do_alloc(size, file, line, caller, -1);
#endif
    if (!ptr)
        return do_alloc(size, file, line, caller, -1);
    lazy_init();
    if (size == 0) {
        do_free(ptr, file, line, strict);
        return NULL;
    }

    lock();
    rz_block *b = reg_find(ptr);
    if (!b) {
        rz_violation_kind k = freed_contains(ptr) ? RZ_DOUBLE_FREE : RZ_INVALID_FREE;
#ifdef RZ_PRELOAD
        if (k == RZ_INVALID_FREE && !strict) {
            unlock();
            return g_real_realloc ? g_real_realloc(ptr, size) : NULL;
        }
#endif
        rz_violation v = { k, ptr, file, line, NULL, 0 };
        viol_push(&v);
        unlock();
        emit(&v);
        if (g_abort_on_violation)
            abort();
        return NULL;
    }
    size_t old_size = b->size;
    int guarded = b->guarded;
    unlock();

    void *n = do_alloc(size, file, line, caller, guarded);
    if (!n)
        return NULL; /* original block stays valid */
    memcpy(n, ptr, old_size < size ? old_size : size);
    do_free(ptr, file, line, strict);
    return n;
}

/* ---- public entry points ---------------------------------------------- */

void *rz_malloc(size_t size, const char *file, int line) {
    return do_alloc(size, file, line, NULL, -1);
}
void *rz_calloc(size_t nmemb, size_t size, const char *file, int line) {
    size_t total;
    if (__builtin_mul_overflow(nmemb, size, &total))
        return NULL;
    void *p = do_alloc(total, file, line, NULL, -1);
    if (p)
        memset(p, 0, total);
    return p;
}
void *rz_realloc(void *ptr, size_t size, const char *file, int line) {
    return do_realloc(ptr, size, file, line, NULL, 1);
}
void rz_free(void *ptr, const char *file, int line) {
    do_free(ptr, file, line, 1);
}

/* ---- configuration ----------------------------------------------------- */

void rz_set_abort_on_violation(int e) { g_abort_on_violation = e ? 1 : 0; g_abort_set = 1; }
void rz_set_guard_pages(int e)        { g_guard_pages = e ? 1 : 0; g_guard_set = 1; }
void rz_set_quiet(int e)              { g_quiet = e ? 1 : 0; g_quiet_set = 1; }
void rz_set_violation_callback(rz_violation_cb cb, void *user) {
    g_cb = cb;
    g_cb_user = user;
}

/* ---- non aborting checks ---------------------------------------------- */

rz_violation_kind rz_check(void *ptr) {
    lazy_init();
    rz_violation pend[2];
    int np = 0;
    rz_violation_kind ret = RZ_OK;

    lock();
    rz_block *b = reg_find(ptr);
    if (!b) {
        unlock();
        return RZ_INVALID_FREE;
    }
    if (!canary_ok_front(b)) { pend[np++] = viol_from_block(b, RZ_UNDERFLOW); ret = RZ_UNDERFLOW; }
    if (!canary_ok_rear(b))  { pend[np++] = viol_from_block(b, RZ_OVERFLOW); if (ret == RZ_OK) ret = RZ_OVERFLOW; }
    for (int i = 0; i < np; i++)
        viol_push(&pend[i]);
    unlock();

    for (int i = 0; i < np; i++)
        emit(&pend[i]);
    return ret;
}

size_t rz_check_all(void) {
    lazy_init();
    rz_violation *tmp = NULL;
    size_t n = 0, cap = 0;

    lock();
    for (size_t i = 0; i < g_nbuckets; i++) {
        for (rz_block *b = g_buckets[i]; b; b = b->hnext) {
            rz_violation_kind k[2];
            int m = 0;
            if (!canary_ok_front(b)) k[m++] = RZ_UNDERFLOW;
            if (!canary_ok_rear(b))  k[m++] = RZ_OVERFLOW;
            for (int j = 0; j < m; j++) {
                if (n == cap) {
                    size_t nc = cap ? cap * 2 : 16;
                    rz_violation *nt = sys_realloc(tmp, nc * sizeof *nt);
                    if (!nt) { m = j; break; }
                    tmp = nt;
                    cap = nc;
                }
                tmp[n++] = viol_from_block(b, k[j]);
            }
        }
    }
    for (size_t i = 0; i < n; i++)
        viol_push(&tmp[i]);
    unlock();

    for (size_t i = 0; i < n; i++)
        emit(&tmp[i]);
    sys_free(tmp);
    return n;
}

size_t rz_violation_count(void) {
    lazy_init();
    lock();
    size_t n = g_viol_len;
    unlock();
    return n;
}
int rz_get_violation(size_t index, rz_violation *out) {
    lazy_init();
    lock();
    int ok = 0;
    if (index < g_viol_len) {
        *out = g_viol[index];
        ok = 1;
    }
    unlock();
    return ok;
}
void rz_clear_violations(void) {
    lazy_init();
    lock();
    g_viol_len = 0;
    unlock();
}

/* ---- leaks ------------------------------------------------------------- */

static int site_match(const rz_leak_site *s, const rz_block *b) {
    if (b->file)
        return s->file && strcmp(s->file, b->file) == 0 && s->line == b->line;
    return s->file == NULL && s->caller == b->caller;
}

/* called with the lock held; caller frees *out */
static size_t gather_leaks(rz_leak_site **out) {
    rz_leak_site *arr = NULL;
    size_t n = 0, cap = 0;
    for (size_t i = 0; i < g_nbuckets; i++) {
        for (rz_block *b = g_buckets[i]; b; b = b->hnext) {
            size_t j;
            for (j = 0; j < n; j++)
                if (site_match(&arr[j], b))
                    break;
            if (j == n) {
                if (n == cap) {
                    size_t nc = cap ? cap * 2 : 16;
                    rz_leak_site *na = sys_realloc(arr, nc * sizeof *na);
                    if (!na)
                        break;
                    arr = na;
                    cap = nc;
                }
                arr[n].file = b->file;
                arr[n].line = b->line;
                arr[n].caller = b->caller;
                arr[n].blocks = 0;
                arr[n].bytes = 0;
                n++;
            }
            arr[j].blocks++;
            arr[j].bytes += b->size;
        }
    }
    *out = arr;
    return n;
}

size_t rz_leak_sites(rz_leak_site *out, size_t max) {
    lazy_init();
    lock();
    rz_leak_site *arr;
    size_t n = gather_leaks(&arr);
    for (size_t i = 0; i < n && i < max; i++)
        out[i] = arr[i];
    unlock();
    sys_free(arr);
    return n;
}

void rz_report_leaks(void) {
    lazy_init();
    lock();
    rz_leak_site *arr;
    size_t n = gather_leaks(&arr);
    size_t tb = 0, by = 0;
    for (size_t i = 0; i < n; i++) {
        tb += arr[i].blocks;
        by += arr[i].bytes;
    }
    unlock();

    if (tb == 0) {
        sys_free(arr);
        return;
    }
    fprintf(stderr, "redzone: %zu leaked block(s), %zu byte(s)\n", tb, by);
    for (size_t i = 0; i < n; i++) {
        if (arr[i].file) {
            fprintf(stderr, "  %zu block(s), %zu byte(s) from %s:%d\n",
                    arr[i].blocks, arr[i].bytes, arr[i].file, arr[i].line);
        } else {
#ifdef RZ_PRELOAD
            Dl_info di;
            if (arr[i].caller && dladdr(arr[i].caller, &di) && di.dli_sname) {
                fprintf(stderr, "  %zu block(s), %zu byte(s) from %p (%s)\n",
                        arr[i].blocks, arr[i].bytes, arr[i].caller, di.dli_sname);
                continue;
            }
#endif
            fprintf(stderr, "  %zu block(s), %zu byte(s) from %p\n",
                    arr[i].blocks, arr[i].bytes, arr[i].caller);
        }
    }
    sys_free(arr);
}

size_t rz_live_blocks(void) {
    lazy_init();
    lock();
    size_t c = g_count;
    unlock();
    return c;
}
size_t rz_live_bytes(void) {
    lazy_init();
    lock();
    size_t s = 0;
    for (size_t i = 0; i < g_nbuckets; i++)
        for (rz_block *b = g_buckets[i]; b; b = b->hnext)
            s += b->size;
    unlock();
    return s;
}

/* ---- LD_PRELOAD interposers ------------------------------------------- */
#ifdef RZ_PRELOAD

void *malloc(size_t n) {
    return do_alloc(n, NULL, 0, __builtin_return_address(0), -1);
}
void free(void *p) {
    do_free(p, NULL, 0, 0);
}
void *calloc(size_t nmemb, size_t size) {
    size_t total;
    if (__builtin_mul_overflow(nmemb, size, &total))
        return NULL;
    void *p = do_alloc(total, NULL, 0, __builtin_return_address(0), -1);
    if (p)
        memset(p, 0, total);
    return p;
}
void *realloc(void *p, size_t n) {
    return do_realloc(p, n, NULL, 0, __builtin_return_address(0), 0);
}

#endif
