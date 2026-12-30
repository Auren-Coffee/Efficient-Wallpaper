/* drives every core.c entry point the app uses; shared by the test and the fuzzer */
#include <stdlib.h>
#include "core.h"

static void exercise_doc(Doc *d, int max_pages, int width) {
    int n = pp_pages(d);
    for (int i = -1; i <= n && i <= max_pages; i++) {       /* includes out-of-range pages */
        float wh[2];
        pp_size(d, i, wh);
        double hd = (double)width * wh[1] / wh[0];
        int h = hd < 1 ? 1 : hd > 2000 ? 2000 : (int)hd;
        uint8_t *px = malloc((size_t)width * h * 4);
        if (!px) return;
        pp_render(d, i, px, width, h, width * 4, 0);
        pp_render(d, i, px, width, h, width * 4, 1);
        free(px);
        fz_quad q[64];
        for (int k = 0; k <= 4; k++) {
            float p[4] = { wh[0] * k / 4, wh[1] * k / 4, wh[0] * k / 4, wh[1] * k / 4 };
            pp_select(d, i, p, 1, q, 64);
            char *s = pp_text(d, i, p);
            if (s) pp_free(d, s);
        }
        float all[4] = { 0, 0, 1e5f, 1e5f };
        pp_select(d, i, all, 0, q, 64);
        char *s = pp_text(d, i, all);
        if (s) pp_free(d, s);
    }
}
