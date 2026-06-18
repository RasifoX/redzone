#ifndef REDZONE_H
#define REDZONE_H

#include <stddef.h>

/*
 * redzone: a drop in debug allocator.
 *
 * Wrap malloc/free/calloc/realloc with canary red zones, track every live
 * block with its call site, and verify the canaries on free to catch buffer
 * overflow, underflow, double free and free of an unknown pointer. An optional
 * guard page mode backs allocations with mmap so an out of bounds access faults
 * on the spot.
 *
 * Use the redzone_* macros to capture file:line automatically. The rz_* calls
 * are the plain entry points if you already have a call site to record.
 */

typedef enum {
    RZ_OK = 0,
    RZ_UNDERFLOW,     /* leading red zone was written */
    RZ_OVERFLOW,      /* trailing red zone was written */
    RZ_DOUBLE_FREE,   /* pointer freed more than once */
    RZ_INVALID_FREE   /* pointer never handed out by redzone */
} rz_violation_kind;

typedef struct {
    rz_violation_kind kind;
    void *ptr;           /* user pointer involved */
    const char *file;    /* allocation site, NULL when only an address is known */
    int line;
    const void *caller;  /* return address of the allocation site */
    size_t size;         /* requested size of the block */
} rz_violation;

typedef void (*rz_violation_cb)(const rz_violation *v, void *user);

typedef struct {
    const char *file;    /* NULL when only a return address is known */
    int line;
    const void *caller;
    size_t blocks;
    size_t bytes;
} rz_leak_site;

/* core allocation entry points; file may be NULL and line 0 */
void *rz_malloc(size_t size, const char *file, int line);
void *rz_calloc(size_t nmemb, size_t size, const char *file, int line);
void *rz_realloc(void *ptr, size_t size, const char *file, int line);
void  rz_free(void *ptr, const char *file, int line);

#define redzone_malloc(sz)       rz_malloc((sz), __FILE__, __LINE__)
#define redzone_calloc(n, sz)    rz_calloc((n), (sz), __FILE__, __LINE__)
#define redzone_realloc(p, sz)   rz_realloc((p), (sz), __FILE__, __LINE__)
#define redzone_free(p)          rz_free((p), __FILE__, __LINE__)

/* configuration */
void rz_set_abort_on_violation(int enable); /* default on */
void rz_set_guard_pages(int enable);        /* default off */
void rz_set_quiet(int enable);              /* silence the stderr notice */
void rz_set_violation_callback(rz_violation_cb cb, void *user);

/*
 * Non aborting checks. These never kill the process; they record what they find
 * and hand it to the callback. Handy for tests that want to assert a specific
 * violation without a signal.
 */
rz_violation_kind rz_check(void *ptr);  /* verify one live block */
size_t rz_check_all(void);              /* verify every live block, return count */

/* recorded violations */
size_t rz_violation_count(void);
int    rz_get_violation(size_t index, rz_violation *out);
void   rz_clear_violations(void);

/* leak accounting */
size_t rz_live_blocks(void);
size_t rz_live_bytes(void);
size_t rz_leak_sites(rz_leak_site *out, size_t max); /* returns total site count */
void   rz_report_leaks(void);                        /* also runs at exit */

#endif /* REDZONE_H */
