#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>

#include "redzone.h"

static void test_overflow(void) {
    rz_clear_violations();
    unsigned char *p = redzone_malloc(16);
    assert(p);

    p[16] = 0xAA; /* one past the end lands in the trailing red zone */
    assert(rz_check(p) == RZ_OVERFLOW);

    size_t n = rz_violation_count();
    assert(n >= 1);
    rz_violation v;
    assert(rz_get_violation(n - 1, &v));
    assert(v.kind == RZ_OVERFLOW);
    assert(v.file && strstr(v.file, "test_redzone.c"));
    assert(v.size == 16);

    redzone_free(p);
    rz_clear_violations();
}

static void test_underflow(void) {
    rz_clear_violations();
    unsigned char *p = redzone_malloc(16);
    assert(p);

    p[-1] = 0xAA; /* one before the start lands in the leading red zone */
    assert(rz_check(p) == RZ_UNDERFLOW);

    rz_violation v;
    assert(rz_get_violation(rz_violation_count() - 1, &v));
    assert(v.kind == RZ_UNDERFLOW);

    redzone_free(p);
    rz_clear_violations();
}

static void test_double_free(void) {
    unsigned char *p = redzone_malloc(8);
    assert(p);
    redzone_free(p);

    rz_clear_violations();
    redzone_free(p);
    assert(rz_violation_count() == 1);
    rz_violation v;
    assert(rz_get_violation(0, &v));
    assert(v.kind == RZ_DOUBLE_FREE);
    assert(v.ptr == p);
    rz_clear_violations();
}

static void test_invalid_free(void) {
    int stackvar = 0;
    rz_clear_violations();
    redzone_free(&stackvar);
    assert(rz_violation_count() == 1);
    rz_violation v;
    assert(rz_get_violation(0, &v));
    assert(v.kind == RZ_INVALID_FREE);
    rz_clear_violations();
}

static void test_leak_accounting(void) {
    size_t before = rz_live_blocks();

    void *a[5];
    for (int i = 0; i < 5; i++)
        a[i] = redzone_malloc(32); /* same call site for all five */
    assert(rz_live_blocks() == before + 5);

    redzone_free(a[0]);
    redzone_free(a[1]);
    assert(rz_live_blocks() == before + 3);

    rz_leak_site sites[64];
    size_t ns = rz_leak_sites(sites, 64);
    int found = 0;
    for (size_t i = 0; i < ns; i++) {
        if (sites[i].file && strstr(sites[i].file, "test_redzone.c") &&
            sites[i].blocks == 3 && sites[i].bytes == 96)
            found = 1;
    }
    assert(found);

    redzone_free(a[2]);
    redzone_free(a[3]);
    redzone_free(a[4]);
    assert(rz_live_blocks() == before);
}

static void test_calloc(void) {
    rz_clear_violations();
    unsigned char *p = redzone_calloc(4, 8); /* 32 zeroed bytes */
    assert(p);
    for (int i = 0; i < 32; i++)
        assert(p[i] == 0);

    p[32] = 0xAA; /* first byte past the request lands in the trailing zone */
    assert(rz_check(p) == RZ_OVERFLOW);
    redzone_free(p);

    /* a count times size that overflows must fail instead of under allocating */
    assert(redzone_calloc((size_t)-1, 2) == NULL);
    rz_clear_violations();
}

static void test_realloc(void) {
    unsigned char *old = redzone_malloc(16);
    assert(old);
    for (int i = 0; i < 16; i++)
        old[i] = (unsigned char)(i + 1);

    unsigned char *p = redzone_realloc(old, 64);
    assert(p);
    for (int i = 0; i < 16; i++)
        assert(p[i] == (unsigned char)(i + 1)); /* contents preserved */
    for (int i = 0; i < 64; i++)
        p[i] = 0x55;                            /* whole grown region is usable */
    assert(rz_check(p) == RZ_OK);               /* fresh canaries intact */

    /* the block realloc moved away from is gone, freeing it again is a misuse */
    rz_clear_violations();
    redzone_free(old);
    rz_violation v;
    assert(rz_get_violation(0, &v));
    assert(v.kind == RZ_DOUBLE_FREE || v.kind == RZ_INVALID_FREE);
    rz_clear_violations();

    for (int i = 0; i < 16; i++)
        p[i] = (unsigned char)(i + 1);
    p = redzone_realloc(p, 8); /* shrink keeps the surviving prefix */
    assert(p);
    for (int i = 0; i < 8; i++)
        assert(p[i] == (unsigned char)(i + 1));
    assert(rz_check(p) == RZ_OK);

    redzone_free(p);
}

static void test_check_all(void) {
    rz_clear_violations();
    unsigned char *a = redzone_malloc(24);
    unsigned char *b = redzone_malloc(24);
    assert(a && b);
    assert(rz_check_all() == 0); /* both blocks clean */

    b[24] = 0xAA; /* corrupt b's trailing red zone */
    assert(rz_check_all() == 1); /* only b is dirty, a stays clean */

    size_t vc = rz_violation_count();
    assert(vc >= 1);
    rz_violation v;
    assert(rz_get_violation(vc - 1, &v));
    assert(v.kind == RZ_OVERFLOW);
    assert(v.ptr == b); /* the walk fingered the right block */

    redzone_free(a);
    redzone_free(b); /* abort is off, so the recorded overflow does not kill us */
    rz_clear_violations();
}

static int cb_hits;
static rz_violation_kind cb_last;
static void on_violation(const rz_violation *v, void *user) {
    cb_last = v->kind;
    *(int *)user += 1;
}

static void test_callback(void) {
    rz_clear_violations();
    cb_hits = 0;
    cb_last = RZ_OK;
    rz_set_violation_callback(on_violation, &cb_hits);

    unsigned char *p = redzone_malloc(16);
    assert(p);
    p[16] = 0xAA;
    assert(rz_check(p) == RZ_OVERFLOW);
    assert(cb_hits == 1);
    assert(cb_last == RZ_OVERFLOW);

    rz_set_violation_callback(NULL, NULL); /* stop before the free re-reports */
    redzone_free(p);
    rz_clear_violations();
}

static void test_realloc_edges(void) {
    size_t before = rz_live_blocks();

    unsigned char *p = redzone_realloc(NULL, 32); /* NULL means plain malloc */
    assert(p);
    assert(rz_live_blocks() == before + 1);
    for (int i = 0; i < 32; i++)
        p[i] = (unsigned char)i;
    assert(rz_check(p) == RZ_OK);

    void *q = redzone_realloc(p, 0); /* size zero means free */
    assert(q == NULL);
    assert(rz_live_blocks() == before);
}

/* the default configuration aborts at free when a red zone was smashed; run it
   in a child so the signal does not take the whole suite down */
static void test_abort_on_free(void) {
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        rz_set_quiet(1);
        rz_set_abort_on_violation(1);
        unsigned char *p = redzone_malloc(16);
        if (!p)
            _exit(2);
        p[16] = 0xAA;    /* smash the trailing red zone */
        redzone_free(p); /* abort fires here */
        _exit(0);        /* not reached */
    }
    int st = 0;
    assert(waitpid(pid, &st, 0) == pid);
    assert(WIFSIGNALED(st));
    assert(WTERMSIG(st) == SIGABRT);
}

/* the guard page catches overruns off the far end; the near end still relies on
   the leading canary, so an underflow shows up as a recorded violation, not a
   fault. check that path while a block is in guard mode. */
static void test_guard_underflow(void) {
    rz_clear_violations();
    rz_set_guard_pages(1);
    unsigned char *p = redzone_malloc(48);
    rz_set_guard_pages(0);
    assert(p);

    p[-1] = 0xAA; /* corrupt the leading canary */
    assert(rz_check(p) == RZ_UNDERFLOW);

    redzone_free(p); /* abort is off, so this records rather than faults */
    rz_clear_violations();
}

static void test_live_bytes(void) {
    size_t base = rz_live_bytes();
    unsigned char *p = redzone_malloc(100);
    unsigned char *q = redzone_malloc(28);
    assert(p && q);
    assert(rz_live_bytes() == base + 128);

    redzone_free(p);
    assert(rz_live_bytes() == base + 28); /* only the requested size counts, not the zones */
    redzone_free(q);
    assert(rz_live_bytes() == base);
}

static void test_guard_page(void) {
    rz_set_guard_pages(1);
    size_t n = 64;
    unsigned char *p = redzone_malloc(n);
    rz_set_guard_pages(0);
    assert(p);

    p[0] = 1;
    p[n - 1] = 2; /* in bounds access is fine */

    long page = sysconf(_SC_PAGESIZE);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        volatile unsigned char c = p[n + (size_t)page / 2]; /* into the guard page */
        (void)c;
        _exit(0); /* reaching here means no fault, the parent will fail */
    }
    int st = 0;
    assert(waitpid(pid, &st, 0) == pid);
    assert(WIFSIGNALED(st));
    assert(WTERMSIG(st) == SIGSEGV);

    redzone_free(p);
}

int main(void) {
    rz_set_quiet(1);
    rz_set_abort_on_violation(0);

    test_overflow();
    test_underflow();
    test_double_free();
    test_invalid_free();
    test_leak_accounting();
    test_calloc();
    test_realloc();
    test_realloc_edges();
    test_check_all();
    test_callback();
    test_live_bytes();
    test_guard_underflow();
    test_guard_page();
    test_abort_on_free();

    printf("all tests passed\n");
    return 0;
}
