# redzone

A drop in debug allocator for C that catches the usual memory safety bugs:
buffer overflow and underflow, double free, free of a pointer it never handed
out, and leaks. It wraps every allocation with canary red zones, remembers the
call site of each live block, and checks the canaries when you free. There is
also a guard page mode that backs allocations with `mmap` so an out of bounds
access faults right where it happens instead of later.

I wrote it to debug my own C projects without dragging in a full sanitizer
build. It works two ways: link the static library and use the `redzone_*`
macros, or preload the shared object to instrument a program you cannot or do
not want to recompile.

## Build

Needs gcc and GNU make on Linux.

```
make          # static lib, shared object, and the example
make test     # build and run the test suite
```

Artifacts land in `build/`:

- `libredzone.a` static library
- `libredzone.so` LD_PRELOAD shared object
- `overflow_demo` the example below

## Using the library

Include the header, link `build/libredzone.a`, and call the macros. They record
`__FILE__` and `__LINE__` so the reports point back at your code.

```c
#include "redzone.h"

char *buf = redzone_malloc(8);
strcpy(buf, "123456789");   /* one byte too many */
redzone_free(buf);          /* the overflow is caught here */
```

```
cc -Isrc app.c build/libredzone.a -lpthread -o app
```

`redzone_calloc`, `redzone_realloc` and `redzone_free` mirror the standard
functions. `realloc` keeps your data and hands back a block with fresh canaries.

By default a violation prints a line to stderr and aborts. Turn the abort off if
you would rather keep running and inspect the recorded violations yourself:

```c
rz_set_abort_on_violation(0);
```

### Example

`examples/overflow_demo.c` allocates eight bytes and copies ten into them:

```
$ make
$ ./build/overflow_demo
buffer holds: 123456789
redzone: buffer overflow (trailing red zone), block from examples/overflow_demo.c:12, 8 byte(s), ptr 0x5bf32f9d7320
Aborted (core dumped)
```

## Guard page mode

Turn this on and each allocation is placed against a `PROT_NONE` page, with the
end of your buffer against the page boundary (rounded up to 16 bytes). Reading or
writing past that faults immediately, so you get a stack trace at the exact
instruction instead of a canary mismatch reported later at free time. The leading
canary still guards the underflow side.

```c
rz_set_guard_pages(1);
char *p = redzone_malloc(64);
p[64] = 0;   /* SIGSEGV here */
```

This rounds allocations up to the page size, so it costs a lot more memory. Use
it while hunting a specific overrun, not everywhere.

## LD_PRELOAD

The shared object replaces `malloc`, `free`, `calloc` and `realloc`, so you can
instrument an existing binary without touching it. Call sites are recorded as
return addresses and resolved to symbols when they are available (build the
target with `-rdynamic` for names).

```
$ RZ_ABORT=0 LD_PRELOAD=./build/libredzone.so ./your_program
redzone: 1 leaked block(s), 120 byte(s)
  1 block(s), 120 byte(s) from 0x560d9282219f (main)
```

Environment switches, read once at startup:

- `RZ_ABORT` set to `0` to report instead of aborting, default `1`
- `RZ_GUARD` set to `1` to enable guard page mode
- `RZ_QUIET` set to `1` to suppress the per violation stderr line

When you link the static library, a call to the matching `rz_set_*` function wins
over the environment switch, so wiring configuration in code is not undone by a
stray variable in the shell.

Frees of pointers that came from an allocation path redzone does not intercept
are passed straight back to libc, so normal programs keep working under the
preload.

## Checking without aborting

For tests, or for a periodic self check, there is an API that reports instead of
killing the process:

```c
rz_set_abort_on_violation(0);
rz_check(ptr);                 /* returns RZ_OVERFLOW, RZ_UNDERFLOW or RZ_OK */
rz_check_all();                /* walks every live block */

rz_violation v;
if (rz_get_violation(0, &v))
    printf("%d at %s:%d\n", v.kind, v.file, v.line);
```

Leaks can be queried the same way with `rz_leak_sites`, which fills an array of
per call site counts. `rz_report_leaks` prints the same summary and also runs
automatically when the program exits.

## How it works

Every block carries a header allocated on the side, a leading canary, your
region, and a trailing canary. The user pointer is looked up in a hash table
keyed by address, so a free of an unknown pointer is caught without dereferencing
it. A small ring of recently freed pointers lets it tell a double free apart from
a stray pointer. Guard page blocks come from `mmap`, with the user region right
justified against a `PROT_NONE` page and the whole mapping released with
`munmap` on free so use after free faults too.

The registry is behind a mutex, so it is safe to use from threads.

## Tests

`make test` covers overflow and underflow detection, double free and invalid
free, leak accounting, `realloc` preserving contents and canaries, and a forked
child that runs off the end of a guard page and is expected to die with SIGSEGV.

## License

MIT, see LICENSE.
