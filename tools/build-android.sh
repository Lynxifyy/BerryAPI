#!/usr/bin/env bash
# Build BerryAPI for Android (aarch64) using the Android NDK + Dobby.
#
# Usage:
#   ./tools/build-android.sh [NDK_PATH]
#
# Env:
#   NDK_PATH       Android NDK root (or pass as $1). If unset, uses
#                  $ANDROID_NDK_HOME / $ANDROID_NDK_ROOT.
#   BERRY_ABI      target ABI: arm64-v8a (default) | armeabi-v7a
#   BERRY_DOBBY    1 to compile the vendored Dobby from source (default);
#                  0 to link an existing libdobby.so (must be in NDK sysroot).
#
# The output is build-android/<ABI>/libBerryAPI.so — a PIC shared library with
# only BERRY_* exports. Host builds are unaffected (this script is separate).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

# ---------------------------------------------------------------------------
# Source list.
#
# The list lives in tools/sources.mk, shared with the host Makefile, so the two
# builds cannot drift apart. CORE_SRC holds every portable unit (script runtime
# and client modules included); ANDROID_EXTRA_SRC adds the device-only Dobby
# glue. This is parsed *before* the NDK is located so `--sources-only` can
# validate the list on a host with no NDK (see `make check-android-sources`).
# ---------------------------------------------------------------------------
read_sources() {
  # Prints the entries of a "NAME := \ ..." continuation list, one per line.
  awk -v want="$1" '
    $0 ~ "^" want "[ \t]*:?=" { sub(/^[^=]*=[ \t]*/, ""); started = 1 }
    started {
      line = $0
      cont = (line ~ /\\$/)
      sub(/\\[ \t]*$/, "", line)
      gsub(/^[ \t]+|[ \t]+$/, "", line)
      if (line != "") print line
      if (!cont) exit
    }
  ' "$ROOT/tools/sources.mk"
}

mapfile -t SRCS < <(read_sources CORE_SRC)
mapfile -t ANDROID_SRCS < <(read_sources ANDROID_EXTRA_SRC)
mapfile -t C_SRCS < <(read_sources ED25519_SRC)
mapfile -t LZ4_SRCS < <(read_sources LZ4_SRC)
mapfile -t MBEDTLS_SRCS < <(read_sources MBEDTLS_SRC)
# LUAU_SRC is a variable reference in sources.mk, so read the three concrete
# lists it is built from; the awk reader above does not expand Make variables.
mapfile -t LUAU_SRCS < <(read_sources LUAU_AST_SRC; read_sources LUAU_COMPILER_SRC; read_sources LUAU_VM_SRC)
SRCS+=(${ANDROID_SRCS[@]+"${ANDROID_SRCS[@]}"})

if [[ ${#SRCS[@]} -eq 0 ]]; then
  echo "build-android: no sources read from tools/sources.mk" >&2
  exit 2
fi
if [[ ${#LUAU_SRCS[@]} -eq 0 ]]; then
  echo "build-android: LUAU_SRC empty in tools/sources.mk" >&2
  exit 2
fi
if [[ ${#MBEDTLS_SRCS[@]} -eq 0 || ${#LZ4_SRCS[@]} -eq 0 ]]; then
  echo "build-android: MBEDTLS_SRC/LZ4_SRC empty in tools/sources.mk" >&2
  exit 2
fi

# --sources-only: print the exact set the build would compile, one unit per
# line as "<category> <path>", and exit. It needs no NDK, so a plain host can
# assert that the Android build and tools/sources.mk agree (make
# check-android-sources). A path that is listed but missing is a hard error, so
# a renamed file cannot silently drop out of the on-device build.
if [[ "${1:-}" == "--sources-only" ]]; then
  missing=0
  emit() {  # emit <category> <path...>
    local cat="$1"; shift
    for p in "$@"; do
      [[ -f "$ROOT/$p" ]] || { echo "MISSING $p" >&2; missing=1; }
      echo "$cat $p"
    done
  }
  emit CXX "${SRCS[@]}"
  emit LUAU "${LUAU_SRCS[@]}"
  emit CC "${C_SRCS[@]}"
  emit LZ4 "${LZ4_SRCS[@]}"
  emit TLS "${MBEDTLS_SRCS[@]}"
  exit $missing
fi

# ---------------------------------------------------------------------------
# Locate NDK
# ---------------------------------------------------------------------------
find_ndk() {
  local cands=()
  [[ -n "${1:-}" ]] && cands+=("$1")
  [[ -n "${ANDROID_NDK_HOME:-}" ]] && cands+=("$ANDROID_NDK_HOME")
  [[ -n "${ANDROID_NDK_ROOT:-}" ]] && cands+=("$ANDROID_NDK_ROOT")
  [[ -n "${ANDROID_HOME:-}" ]] && cands+=("$ANDROID_HOME/ndk/$(ls -1 "$ANDROID_HOME/ndk" 2>/dev/null | head -1)")
  for c in "${cands[@]}"; do
    if [[ -n "$c" && -x "$c/toolchains/llvm/prebuilt/linux-x86_64/bin/clang" ]]; then
      echo "$c"
      return 0
    fi
  done
  return 1
}

NDK="$(find_ndk "${1:-}" || true)"
if [[ -z "$NDK" ]]; then
  echo "build-android: Android NDK not found." >&2
  echo "  Install one and re-run, e.g.:" >&2
  echo "    ./tools/build-android.sh ~/Android/Sdk/ndk/27.0.12077973" >&2
  echo "  Or export ANDROID_NDK_HOME." >&2
  exit 2
fi
echo "build-android: NDK = $NDK"

ABI="${BERRY_ABI:-arm64-v8a}"
case "$ABI" in
  arm64-v8a)  TOOL="aarch64-linux-android24-clang";  TRIPLE="aarch64-linux-android"
              HOOK_ARCH_DEFINE="HOOK_MACHINE_ARCH_ARM64" ;;
  armeabi-v7a) TOOL="armv7a-linux-androideabi24-clang"; TRIPLE="armv7a-linux-androideabi"
              HOOK_ARCH_DEFINE="HOOK_MACHINE_ARCH_ARM" ;;
  *) echo "Unsupported BERRY_ABI=$ABI (use arm64-v8a|armeabi-v7a)" >&2; exit 2 ;;
esac

BIN="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
CC="$BIN/$TOOL"
CXX="$BIN/$TOOL++"
AR="$BIN/llvm-ar"
RANLIB="$BIN/llvm-ranlib"
STRIP="$BIN/llvm-strip"

OUT="$ROOT/build-android/$ABI"
mkdir -p "$OUT"
echo "build-android: ABI=$ABI out=$OUT"

# Exceptions are enabled to match the host build: the hook chain wraps each
# handler in try/catch so one faulting handler is isolated and auto-disabled
# rather than taking the whole chain (and the game) down. Compiling this
# translation unit with -fno-exceptions fails outright, which is why the host
# build never set it; the Android build must agree.
COMMON_FLAGS=(-std=c++17 -O2 -fPIC -fvisibility=hidden -fno-rtti
              "-DBERRY_BUILD_SHARED" "-DBERRY_PLATFORM_ANDROID=1"
              "-I$ROOT/include" "-I$ROOT/third_party/ed25519"
              "-I$ROOT/third_party/mbedtls/include"
              "-DMBEDTLS_CONFIG_FILE=\"mbedtls/mbedtls_config.h\""
              "-I$ROOT/third_party/lz4/lib"
              "-I$ROOT/third_party/luau/Common/include"
              "-I$ROOT/third_party/luau/Ast/include"
              "-I$ROOT/third_party/luau/Compiler/include"
              "-I$ROOT/third_party/luau/VM/include")

# Vendored Luau is upstream code that is warning-clean only under its own flag
# set; it is compiled with -w and its own include roots, and it does not use C++
# exceptions (it uses setjmp/longjmp), so -fno-exceptions is fine.
LUAU_FLAGS=(-std=c++17 -O2 -fPIC -fvisibility=hidden -w
            "-I$ROOT/third_party/luau/Common/include"
            "-I$ROOT/third_party/luau/Ast/include"
            "-I$ROOT/third_party/luau/Compiler/include"
            "-I$ROOT/third_party/luau/VM/include")

# Vendored Ed25519 is C99, so it is compiled by $CC with its own flags and no
# seed source (key generation is caller-supplied, as on the host build).
C_COMMON_FLAGS=(-std=c99 -O2 -fPIC -fvisibility=hidden -DED25519_NO_SEED
                "-I$ROOT/third_party/ed25519")
# Vendored LZ4 and mbedTLS are C99 and warning-clean only under their own flag
# set (upstream builds them with -w). mbedTLS takes the vendored config through
# MBEDTLS_CONFIG_FILE, the same one the host shared build uses, so the on-device
# and host stacks cannot drift.
LZ4_COMMON_FLAGS=(-std=c99 -O2 -fPIC -fvisibility=hidden -w
                  "-I$ROOT/third_party/lz4/lib")
MBEDTLS_COMMON_FLAGS=(-std=c99 -O2 -fPIC -fvisibility=hidden -w
                      "-I$ROOT/third_party/mbedtls/include"
                      "-DMBEDTLS_CONFIG_FILE=\"mbedtls/mbedtls_config.h\"")
LDFLAGS=(-shared -fvisibility=hidden -Wl,--gc-sections -Wl,-z,relro -Wl,-z,now
         -Wl,--version-script="$ROOT/tools/berry.exports.map"
         -ldl)

# ---------------------------------------------------------------------------
# Dobby (vendored). Compile from source by default.
# ---------------------------------------------------------------------------
DOBBY_OBJS=()
if [[ "${BERRY_DOBBY:-1}" == "1" ]]; then
  if [[ ! -d "$ROOT/third_party/Dobby/source" ]]; then
    echo "build-android: third_party/Dobby missing (run vendor script?)" >&2
    exit 2
  fi
  # Dobby full build needs its CMake (thunks / platform glue per ABI). Use it.
  if command -v cmake >/dev/null 2>&1; then
    DOBBY_PREFIX="$ROOT/build-android/dobby-$ABI"
    if ! "$CC" --version >/dev/null 2>&1; then
      echo "build-android: clang missing for $ABI" >&2
      exit 2
    fi
    # Most NDKs bundle a CMake toolchain; Dobby also works with a direct
    # NDK cross file. We drive CMake with the clang toolchain manually.
    cmake -S "$ROOT/third_party/Dobby" -B "$DOBBY_PREFIX" \
      -DCMAKE_SYSTEM_NAME=Android \
      -DCMAKE_SYSTEM_VERSION=24 \
      -DCMAKE_ANDROID_ARCH_ABI="$ABI" \
      -DCMAKE_ANDROID_NDK="$NDK" \
      -DCMAKE_ANDROID_STL_TYPE=c++_static \
      -DCMAKE_BUILD_TYPE=Release \
      -DBUILD_TESTING=OFF -DDOBBY_GENERATE_SHARED=ON \
      >/dev/null
    cmake --build "$DOBBY_PREFIX" --target dobby -- -j"$(nproc 2>/dev/null || echo 4)" >/dev/null
    DOBBY_LIB="$DOBBY_PREFIX/libdobby.so"
    LDFLAGS+=("$DOBBY_LIB")
  else
    echo "build-android: cmake required to build Dobby from source" >&2
    exit 2
  fi
  COMMON_FLAGS+=("-DBERRY_HOOK_ENGINE_DOBBY=1" "-D$HOOK_ARCH_DEFINE"
                 "-I$ROOT/third_party/Dobby/include")
  LDFLAGS+=("-llog")
fi

# ---------------------------------------------------------------------------
# Compile BerryAPI core.
#
# The source list was parsed at the top of this script (so `--sources-only` can
# validate it without an NDK); here it is only reported.
# ---------------------------------------------------------------------------
echo "build-android: ${#SRCS[@]} C++ units, ${#C_SRCS[@]} Ed25519, ${#LZ4_SRCS[@]} LZ4, ${#MBEDTLS_SRCS[@]} mbedTLS and ${#LUAU_SRCS[@]} Luau units from tools/sources.mk"

OBJS=()
for s in "${SRCS[@]}"; do
  obj="$OUT/${s//\//_}.o"
  echo "  CXX $s"
  "$CXX" "${COMMON_FLAGS[@]}" -c "$ROOT/$s" -o "$obj" &
  while (( $(jobs -rp | wc -l) >= $(nproc) )); do wait -n; done
  OBJS+=("$obj")
done
wait
for s in "${LUAU_SRCS[@]}"; do
  obj="$OUT/${s//\//_}.o"
  echo "  LUAU $s"
  "$CXX" "${LUAU_FLAGS[@]}" -c "$ROOT/$s" -o "$obj" &
  while (( $(jobs -rp | wc -l) >= $(nproc) )); do wait -n; done
  OBJS+=("$obj")
done
wait
for s in "${C_SRCS[@]}"; do
  obj="$OUT/${s//\//_}.o"
  echo "  CC  $s"
  "$CC" "${C_COMMON_FLAGS[@]}" -c "$ROOT/$s" -o "$obj" &
  while (( $(jobs -rp | wc -l) >= $(nproc) )); do wait -n; done
  OBJS+=("$obj")
done
wait
for s in "${LZ4_SRCS[@]}"; do
  obj="$OUT/${s//\//_}.o"
  echo "  LZ4 $s"
  "$CC" "${LZ4_COMMON_FLAGS[@]}" -c "$ROOT/$s" -o "$obj" &
  while (( $(jobs -rp | wc -l) >= $(nproc) )); do wait -n; done
  OBJS+=("$obj")
done
wait
for s in "${MBEDTLS_SRCS[@]}"; do
  obj="$OUT/${s//\//_}.o"
  echo "  TLS $s"
  "$CC" "${MBEDTLS_COMMON_FLAGS[@]}" -c "$ROOT/$s" -o "$obj" &
  while (( $(jobs -rp | wc -l) >= $(nproc) )); do wait -n; done
  OBJS+=("$obj")
done
wait

"$CXX" "${LDFLAGS[@]}" "${OBJS[@]}" -o "$OUT/libBerryAPI.so"
"$STRIP" --strip-unneeded "$OUT/libBerryAPI.so"
echo "build-android: OK -> $OUT/libBerryAPI.so"
# `file` is not present on every build host; fall back to the NDK's readelf so
# the ABI/arch of the artefact is still reported.
if command -v file >/dev/null 2>&1; then
  file "$OUT/libBerryAPI.so"
elif command -v "$BIN/llvm-readelf" >/dev/null 2>&1; then
  "$BIN/llvm-readelf" -h "$OUT/libBerryAPI.so" | grep -E "Class:|Machine:|Type:"
fi