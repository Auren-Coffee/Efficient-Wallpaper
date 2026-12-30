#!/bin/sh
# builds MuPDF and the reflow executable for arm64 (needs ANDROID_NDK_LATEST_HOME or NDK)
set -e
NDK=${NDK:-$ANDROID_NDK_LATEST_HOME}
T=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin
[ -d mupdf ] || git clone --depth 1 --branch 1.23.10 --recursive --shallow-submodules https://github.com/ArtifexSoftware/mupdf.git
make -C mupdf -j$(nproc) OUT=build/android build=release HAVE_X11=no HAVE_GLUT=no HAVE_OBJCOPY=no \
  CC=$T/aarch64-linux-android29-clang CXX=$T/aarch64-linux-android29-clang++ AR=$T/llvm-ar RANLIB=$T/llvm-ranlib XCFLAGS=-fPIC libs
mkdir -p app/src/main/jniLibs/arm64-v8a
$T/aarch64-linux-android29-clang -O2 -fPIE -pie -Imupdf/include app/src/main/cpp/reflow.c \
  mupdf/build/android/libmupdf.a mupdf/build/android/libmupdf-third.a -lm -llog -Wl,-z,max-page-size=16384 \
  -o app/src/main/jniLibs/arm64-v8a/libreflow.so
