/* usage: test_core [-t] file.pdf...   -t also hammers one document from two threads */
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include "exercise.h"

static void *run(void *d) { exercise_doc(d, 8, 200); return NULL; }

int main(int argc, char **argv) {
    int threads = argc > 1 && !strcmp(argv[1], "-t");
    for (int f = 1 + threads; f < argc; f++) {
        for (int round = 0; round < (threads ? 1 : 3); round++) {   /* repeated open/close exposes leaks */
            Doc *d = pp_open(argv[f]);
            if (!d) { fprintf(stderr, "skip %s\n", argv[f]); break; }
            if (threads) {
                pthread_t a, b;
                pthread_create(&a, NULL, run, d); pthread_create(&b, NULL, run, d);
                pthread_join(a, NULL); pthread_join(b, NULL);
            } else exercise_doc(d, 50, 600);
            pp_close(d);
        }
    }
    pp_close(NULL);
    return 0;
}
