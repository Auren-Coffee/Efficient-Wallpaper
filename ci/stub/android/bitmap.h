/* just enough of <android/bitmap.h> to analyse pdf.c on the CI host */
#include <jni.h>
#include <stdint.h>
#define ANDROID_BITMAP_FORMAT_RGBA_8888 1
typedef struct { uint32_t width, height, stride; int32_t format; uint32_t flags; } AndroidBitmapInfo;
int AndroidBitmap_getInfo(JNIEnv *env, jobject bmp, AndroidBitmapInfo *info);
int AndroidBitmap_lockPixels(JNIEnv *env, jobject bmp, void **addr);
int AndroidBitmap_unlockPixels(JNIEnv *env, jobject bmp);
