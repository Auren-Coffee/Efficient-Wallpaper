/* Platform-free PDF core, so CI can run it under sanitizers, valgrind and a fuzzer */
#include <mupdf/fitz.h>
#include <stdint.h>
typedef struct Doc Doc;
Doc  *pp_open(const char *path);                 /* NULL if unreadable or password protected */
void  pp_close(Doc *d);
int   pp_pages(Doc *d);
void  pp_size(Doc *d, int page, float wh[2]);
int   pp_render(Doc *d, int page, uint8_t *rgba, int w, int h, int stride, int dark);
/* pts = ax,ay,bx,by in page units; with word != 0 they are updated to the snapped ends */
int   pp_select(Doc *d, int page, float pts[4], int word, fz_quad *q, int max);
char *pp_text(Doc *d, int page, const float pts[4]);   /* release with pp_free */
void  pp_free(Doc *d, char *s);
