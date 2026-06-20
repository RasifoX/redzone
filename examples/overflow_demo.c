#include <stdio.h>
#include <string.h>

#include "redzone.h"

/*
 * A small program with a real bug: it copies ten bytes (nine plus the
 * terminator) into an eight byte buffer. redzone notices the trailing red
 * zone was clobbered when the block is freed and reports the allocation site.
 */
int main(void) {
    char *buf = redzone_malloc(8);
    if (!buf)
        return 1;

    strcpy(buf, "123456789"); /* writes past the eight bytes we asked for */
    printf("buffer holds: %s\n", buf);

    redzone_free(buf); /* the overflow is caught here */
    return 0;
}
