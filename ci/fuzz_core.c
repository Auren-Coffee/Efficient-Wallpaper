#include <stdio.h>
#include <unistd.h>
#include "exercise.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    char path[64];
    snprintf(path, sizeof path, "/tmp/fuzz-%d.pdf", (int)getpid());
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    fwrite(data, 1, size, f);
    fclose(f);
    Doc *d = pp_open(path);
    if (d) { exercise_doc(d, 3, 120); pp_close(d); }
    unlink(path);
    return 0;
}
