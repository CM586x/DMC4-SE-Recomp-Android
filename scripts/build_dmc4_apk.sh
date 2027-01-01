#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

SDK="$HOME/Android/Sdk"
NDK="$SDK/ndk/27.2.12479018"
NDK_CC="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android26-clang"
NDK_CXX="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android26-clang++"
BT="$SDK/build-tools/35.0.0"
JAR="$SDK/platforms/android-35/android.jar"
DXVK_SRC="framework/third_party/dxvk"
DXVK_OUT="build/dxvk-android"
AT_SRC="framework/third_party/libadrenotools"
AT_OUT="build/adrenotools"

mkdir -p build/android_gen build/android_w32 build/android_dmc4 build/apk_out/classes build/thinlto_cache "$AT_OUT"

if [ ! -e build/android_ffmpeg ] && [ -d "$HOME/RE1-Remake-Recomp/build/android_ffmpeg" ]; then
  ln -s "$HOME/RE1-Remake-Recomp/build/android_ffmpeg" build/android_ffmpeg
fi

OPT_FLAGS="-O3 -mtune=cortex-a720 -moutline-atomics -flto=thin -fvisibility=hidden -fno-stack-protector -fno-math-errno -fno-trapping-math -ffp-contract=fast -fomit-frame-pointer -fPIC -DRT_TSO=0 -DRT_NO_D3D9_BRIDGE"
GEN_CFLAGS="$OPT_FLAGS -Iframework/win32/runtime -Igen -Wno-unused-variable -Wno-unused-but-set-variable -Wno-unused-label -Wno-parentheses-equality -Wno-implicit-function-declaration"
W32_CFLAGS="$OPT_FLAGS -Iframework/win32/runtime -Ibuild/android_ffmpeg/include -Wno-unused-variable -Wno-unused-but-set-variable -Wno-unused-label -Wno-parentheses-equality"

# Automatically invalidate stale .o files whenever compiler flags or cpu32.h change
STAMP_FILE="build/.cflags_stamp"
CUR_SIG="$OPT_FLAGS"
if [ ! -f "$STAMP_FILE" ] || [ "$(cat "$STAMP_FILE")" != "$CUR_SIG" ]; then
  echo "  [clean] Compiler flags changed -> rebuilding all .o files with $OPT_FLAGS"
  rm -f build/android_gen/*.o build/android_w32/*.o build/android_dmc4/*.o
  rm -rf build/thinlto_cache/*
  printf '%s' "$CUR_SIG" > "$STAMP_FILE"
fi

echo "[1/5] Checking lifted gen/*.o (93 files)..."
shopt -s nullglob
GEN_FILES=(gen/*.c)
printf '%s\0' "${GEN_FILES[@]}" | xargs -0 -P "$(nproc)" -I{} bash -c '
  f="$1"
  out="build/android_gen/$(basename "${f%.c}.o")"
  if [ ! -f "$out" ] || [ "$f" -nt "$out" ] || [ framework/win32/runtime/cpu32.h -nt "$out" ]; then
    "'"$NDK_CC"'" '"$GEN_CFLAGS"' -c "$f" -o "$out"
    echo "  [gen ok] $(basename "$out")"
  fi
' _ {}

echo "[2/5] Compiling Win32 runtime + DMC4 Android entry + D3D10 DXVK bridge..."
for f in framework/win32/runtime/rt32.c framework/win32/runtime/native32.c framework/win32/runtime/imports.c \
         framework/win32/runtime/kernel32.c framework/win32/runtime/crt.c framework/win32/runtime/user32.c \
         framework/win32/runtime/misc.c framework/win32/runtime/com32.c framework/win32/runtime/dinput8.c \
         framework/win32/runtime/steam32.c framework/win32/runtime/wmvcore.c framework/win32/runtime/xaudio2_9.c; do
  out="build/android_w32/$(basename "${f%.c}.o")"
  if [ ! -f "$out" ] || [ "$f" -nt "$out" ] || [ framework/win32/runtime/tables32.h -nt "$out" ] || \
     [ framework/win32/runtime/cpu32.h -nt "$out" ] || [ framework/win32/runtime/com32.h -nt "$out" ] || \
     [ framework/win32/runtime/rt32.h -nt "$out" ]; then
    "$NDK_CC" $W32_CFLAGS -c "$f" -o "$out"
    echo "  [w32 ok] $(basename "$out")"
  fi
done

"$NDK_CC" $OPT_FLAGS -Iframework/win32/runtime -I"$NDK/sources/android/native_app_glue" \
  -c src/android/android_platform.c -o build/android_dmc4/android_platform.o
"$NDK_CC" -O3 -mtune=cortex-a720 -moutline-atomics -fno-stack-protector -fno-math-errno -fno-trapping-math -ffp-contract=fast -fomit-frame-pointer -fPIC -DRT_TSO=0 -DRT_NO_D3D9_BRIDGE \
  -Iframework/win32/runtime -I"$NDK/sources/android/native_app_glue" \
  -c src/android/dmc4_entry.c -o build/android_dmc4/dmc4_entry.o
"$NDK_CC" -O3 -fPIC -I"$NDK/sources/android/native_app_glue" \
  -c "$NDK/sources/android/native_app_glue/android_native_app_glue.c" -o build/android_dmc4/native_app_glue.o
"$NDK_CXX" $OPT_FLAGS -std=c++17 \
  -Iframework/win32/runtime -I"$DXVK_SRC/include" -I"$DXVK_SRC/include/native/windows" -I"$DXVK_SRC/include/native/directx" \
  -Wno-unused-parameter -Wno-missing-field-initializers -Wno-extern-c-compat \
  -c src/android/d3d10_bridge.cpp -o build/android_dmc4/d3d10_bridge.o
"$NDK_CXX" -O2 -std=c++17 -fPIC -fno-stack-protector \
  -c src/android/vulkan_driver_loader.cpp -o build/android_dmc4/vulkan_driver_loader.o
echo "  [dmc4 ok] platform, entry, native_app_glue, d3d10_bridge, vulkan_driver_loader"

echo "[2b/5] Building libadrenotools + hook libraries (arm64-v8a, 16KB page aligned)..."
AT_INC="-I$AT_SRC/include -I$AT_SRC/src -I$AT_SRC/lib/linkernsbypass"
"$NDK_CXX" -O2 -std=c++17 -fPIC -fno-stack-protector $AT_INC \
  -c "$AT_SRC/lib/linkernsbypass/android_linker_ns.cpp" -o "$AT_OUT/android_linker_ns.o"
"$NDK_CXX" -O2 -std=c++17 -fPIC -fno-stack-protector $AT_INC \
  -c "$AT_SRC/lib/linkernsbypass/elf_soname_patcher.cpp" -o "$AT_OUT/elf_soname_patcher.o"
"$NDK_CXX" -O2 -std=c++17 -fPIC -fno-stack-protector $AT_INC \
  -c "$AT_SRC/src/driver.cpp" -o "$AT_OUT/driver.o"
"$NDK_CXX" -O2 -std=c++17 -fPIC -fvisibility=hidden -fno-stack-protector $AT_INC \
  -c "$AT_SRC/src/hook/hook_impl.cpp" -o "$AT_OUT/hook_impl.o"
"$NDK_CC"  -O2 -fPIC -fvisibility=hidden -fno-stack-protector $AT_INC \
  -c "$AT_SRC/src/hook/main_hook.c" -o "$AT_OUT/main_hook.o"
"$NDK_CC"  -O2 -fPIC -fvisibility=hidden -fno-stack-protector $AT_INC \
  -c "$AT_SRC/src/hook/file_redirect_hook.c" -o "$AT_OUT/file_redirect_hook.o"

"$NDK_CXX" -shared -static-libstdc++ -fuse-ld=lld -Wl,-z,max-page-size=16384 \
  -Wl,-soname,libhook_impl.so \
  "$AT_OUT/hook_impl.o" "$AT_OUT/android_linker_ns.o" "$AT_OUT/elf_soname_patcher.o" \
  -landroid -ldl -llog -o "$AT_OUT/libhook_impl.so"
"$NDK_CC" -shared -fuse-ld=lld -Wl,-z,global -Wl,-z,max-page-size=16384 \
  -Wl,-soname,libmain_hook.so \
  "$AT_OUT/main_hook.o" -L"$AT_OUT" -lhook_impl -o "$AT_OUT/libmain_hook.so"
"$NDK_CC" -shared -fuse-ld=lld -Wl,-z,global -Wl,-z,max-page-size=16384 \
  -Wl,-soname,libfile_redirect_hook.so \
  "$AT_OUT/file_redirect_hook.o" -L"$AT_OUT" -lhook_impl -o "$AT_OUT/libfile_redirect_hook.so"
"$NDK_CXX" -shared -static-libstdc++ -fuse-ld=lld -Wl,-z,max-page-size=16384 \
  -Wl,-soname,libadrenotools.so \
  "$AT_OUT/driver.o" "$AT_OUT/android_linker_ns.o" "$AT_OUT/elf_soname_patcher.o" \
  -landroid -ldl -llog -o "$AT_OUT/libadrenotools.so"
ls -lh "$AT_OUT"/*.so

echo "[3/5] Linking libdmc4recomp.so (ThinLTO O3 + hidden visibility, zero internal PLT)..."
"$NDK_CXX" -shared -static-libstdc++ -fuse-ld=lld -flto=thin -Wl,--lto-O3 \
  -Wl,--thinlto-jobs=all -Wl,--thinlto-cache-dir=build/thinlto_cache \
  -Wl,-soname,libdmc4recomp.so -Wl,-Bsymbolic -Wl,-u,ANativeActivity_onCreate -Wl,-u,dmc4_get_vulkan_proc_addr \
  build/android_w32/*.o build/android_dmc4/*.o build/android_gen/*.o \
  build/android_ffmpeg/lib/libavformat.a build/android_ffmpeg/lib/libavcodec.a \
  build/android_ffmpeg/lib/libswscale.a build/android_ffmpeg/lib/libswresample.a \
  build/android_ffmpeg/lib/libavutil.a \
  -lz -lm -laaudio -landroid -llog -ldl \
  -o build/apk_out/libdmc4recomp.so
ls -lh build/apk_out/libdmc4recomp.so

echo "[4/5] Compiling MainActivity.java -> classes.dex & packaging APK..."
rm -rf build/apk_out/classes/* build/apk_out/classes.dex
javac -source 8 -target 8 -Xlint:-options -classpath "$JAR" -d build/apk_out/classes \
  android_pkg/src/com/dmc4recomp/android/MainActivity.java
"$BT/d8" --min-api 26 --lib "$JAR" --output build/apk_out $(find build/apk_out/classes -name '*.class')

rm -f build/apk_out/res.zip build/apk_out/unaligned.apk build/apk_out/aligned.apk
RES_DIR="android_pkg/res"
if [ -d local_res ]; then
  rm -rf build/apk_out/res_merged
  cp -a android_pkg/res build/apk_out/res_merged
  cp -a local_res/. build/apk_out/res_merged/
  RES_DIR="build/apk_out/res_merged"
  echo "  [res] Using local_res/ icon overlay (gitignored)"
fi
"$BT/aapt2" compile --dir "$RES_DIR" -o build/apk_out/res.zip
"$BT/aapt2" link -o build/apk_out/unaligned.apk -I "$JAR" --manifest android_pkg/AndroidManifest.xml build/apk_out/res.zip
python3 - <<'PY'
import zipfile
with zipfile.ZipFile("build/apk_out/unaligned.apk", "a") as z:
    z.write("build/apk_out/classes.dex", "classes.dex", compress_type=zipfile.ZIP_DEFLATED)
    z.write("build/apk_out/libdmc4recomp.so", "lib/arm64-v8a/libdmc4recomp.so", compress_type=zipfile.ZIP_STORED)
    z.write("build/dxvk-android/src/dxgi/libdxvk_dxgi.so", "lib/arm64-v8a/libdxvk_dxgi.so", compress_type=zipfile.ZIP_STORED)
    z.write("build/dxvk-android/src/d3d11/libdxvk_d3d11.so", "lib/arm64-v8a/libdxvk_d3d11.so", compress_type=zipfile.ZIP_STORED)
    z.write("build/dxvk-android/src/d3d10/libdxvk_d3d10core.so", "lib/arm64-v8a/libdxvk_d3d10core.so", compress_type=zipfile.ZIP_STORED)
    z.write("build/adrenotools/libadrenotools.so", "lib/arm64-v8a/libadrenotools.so", compress_type=zipfile.ZIP_STORED)
    z.write("build/adrenotools/libhook_impl.so", "lib/arm64-v8a/libhook_impl.so", compress_type=zipfile.ZIP_STORED)
    z.write("build/adrenotools/libmain_hook.so", "lib/arm64-v8a/libmain_hook.so", compress_type=zipfile.ZIP_STORED)
    z.write("build/adrenotools/libfile_redirect_hook.so", "lib/arm64-v8a/libfile_redirect_hook.so", compress_type=zipfile.ZIP_STORED)
PY
"$BT/zipalign" -f 4 build/apk_out/unaligned.apk build/apk_out/aligned.apk

echo "[5/5] Signing APK..."
KS="build/apk_out/debug.keystore"
if [ ! -f "$KS" ]; then
  keytool -genkeypair -v -keystore "$KS" -storepass android -keypass android \
    -alias androiddebugkey -keyalg RSA -keysize 2048 -validity 10000 \
    -dname "CN=DMC4Recomp,O=Android,C=PH" >/dev/null 2>&1
fi
"$BT/apksigner" sign --ks "$KS" --ks-pass pass:android --key-pass pass:android \
  --out build/DMC4Recomp-arm64.apk build/apk_out/aligned.apk

cp build/DMC4Recomp-arm64.apk /mnt/c/Users/Carlo/Desktop/DMC4Recomp-arm64.apk
ls -lh build/DMC4Recomp-arm64.apk
echo "DONE: DMC4Recomp-arm64.apk copied to Desktop!"
