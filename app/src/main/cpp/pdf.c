/* JNI glue only; the logic lives in core.c. Kotlin owns each handle and closes it once. */
#include <jni.h>
#include <android/bitmap.h>
#include <stdlib.h>
#include <string.h>
#include "core.h"

#define J(r, n) JNIEXPORT r JNICALL Java_org_reader_pdf_Native_##n
#define DOC ((Doc *)(intptr_t)h)
#define MAXQ 2048

J(jlong, open)(JNIEnv *e, jobject o, jstring path) {
    const char *p = (*e)->GetStringUTFChars(e, path, NULL);
    if (!p) return 0;
    Doc *d = pp_open(p);
    (*e)->ReleaseStringUTFChars(e, path, p);
    return (jlong)(intptr_t)d;
}
J(void, close)(JNIEnv *e, jobject o, jlong h) { pp_close(DOC); }
J(jint, pages)(JNIEnv *e, jobject o, jlong h) { return h ? pp_pages(DOC) : 0; }

J(jfloatArray, size)(JNIEnv *e, jobject o, jlong h, jint i) {
    float v[2] = {612, 792};
    if (h) pp_size(DOC, i, v);
    jfloatArray a = (*e)->NewFloatArray(e, 2);
    if (a) (*e)->SetFloatArrayRegion(e, a, 0, 2, v);
    return a;
}

J(jboolean, render)(JNIEnv *e, jobject o, jlong h, jint i, jobject bmp, jboolean dark) {
    AndroidBitmapInfo in; void *px;
    if (!h || AndroidBitmap_getInfo(e, bmp, &in) || in.format != ANDROID_BITMAP_FORMAT_RGBA_8888) return 0;
    if (AndroidBitmap_lockPixels(e, bmp, &px)) return 0;
    int ok = pp_render(DOC, i, px, (int)in.width, (int)in.height, (int)in.stride, dark);
    AndroidBitmap_unlockPixels(e, bmp);
    return ok;
}

/* returns [ax,ay,bx,by, then x0,y0,x1,y1 per highlight]; empty when nothing is selected */
J(jfloatArray, select)(JNIEnv *e, jobject o, jlong h, jint i, jfloat ax, jfloat ay, jfloat bx, jfloat by, jboolean word) {
    float pts[4] = {ax, ay, bx, by};
    fz_quad *q = malloc(MAXQ * sizeof *q);
    float *v = malloc((4 + MAXQ * 4) * sizeof *v);
    int n = (h && q && v) ? pp_select(DOC, i, pts, word, q, MAXQ) : 0;
    int len = n > 0 ? 4 + n * 4 : 0;
    if (len) {
        memcpy(v, pts, sizeof pts);
        for (int k = 0; k < n; k++) { float *r = v + 4 + 4*k; r[0] = q[k].ul.x; r[1] = q[k].ul.y; r[2] = q[k].lr.x; r[3] = q[k].lr.y; }
    }
    jfloatArray a = (*e)->NewFloatArray(e, len);
    if (a && len) (*e)->SetFloatArrayRegion(e, a, 0, len, v);
    free(q); free(v);
    return a;
}

J(jbyteArray, text)(JNIEnv *e, jobject o, jlong h, jint i, jfloat ax, jfloat ay, jfloat bx, jfloat by) {
    float pts[4] = {ax, ay, bx, by};
    char *s = h ? pp_text(DOC, i, pts) : NULL;
    jsize n = s ? (jsize)strlen(s) : 0;
    jbyteArray a = (*e)->NewByteArray(e, n);        /* bytes: JNI strings mangle some Unicode */
    if (a && n) (*e)->SetByteArrayRegion(e, a, 0, n, (const jbyte *)s);
    if (s) pp_free(DOC, s);
    return a;
}
