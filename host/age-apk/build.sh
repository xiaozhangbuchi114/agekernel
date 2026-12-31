#!/bin/bash
# Builds the AGE controller APK without Gradle: javac + d8 + aapt2 + apksigner.
#
# Output: build/age-apk/age-controller.apk (debug signed, installable with
# `adb install -r`).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SDK="${ANDROID_HOME:-$HOME/Library/Android/sdk}"
BT="${BUILD_TOOLS:-$SDK/build-tools/36.0.0}"
PLATFORM="${ANDROID_JAR:-$SDK/platforms/android-36/android.jar}"
CC="${NDK_CC:-$SDK/ndk/29.0.14206865/toolchains/llvm/prebuilt/darwin-x86_64/bin/clang}"
OUT="$ROOT/build/age-apk"
APK="$OUT/age-controller.apk"
# Keep the keystore across builds; otherwise every build gets a new signature and the old app must be uninstalled first.
KEYSTORE="$ROOT/build/age-apk-debug.keystore"

for tool in "$BT/d8" "$BT/aapt2" "$BT/zipalign" "$BT/apksigner"; do
	[ -x "$tool" ] || { echo "missing build tool: $tool" >&2; exit 1; }
done
[ -f "$PLATFORM" ] || { echo "missing android.jar: $PLATFORM" >&2; exit 1; }

rm -rf "$OUT"
mkdir -p "$OUT/classes" "$OUT/assets"

echo "==> native bridge"
"$CC" --target=aarch64-linux-android30 -O2 -static \
	-I "$ROOT/include" -I "$ROOT" \
	"$ROOT/host/age-ring/age_bridge.c" -o "$OUT/assets/age_bridge"

if [ -n "${RINGMAP_KO:-}" ] && [ -f "$RINGMAP_KO" ]; then
	echo "==> bundle ringmap ko: $RINGMAP_KO"
	cp "$RINGMAP_KO" "$OUT/assets/age_ring_map.ko"
fi

for lkm in age_ring_map_5.4.ko age_ring_map_5.10.ko age_ring_map_5.15.ko \
        age_ring_map_6.6.ko age_ring_map_6.12.ko age_ring_map_6.18.ko; do
	if [ -f "$ROOT/host/age-apk/lkm/$lkm" ]; then
		echo "==> bundle $lkm"
		cp "$ROOT/host/age-apk/lkm/$lkm" "$OUT/assets/$lkm"
	else
		echo "WARN: missing host/age-apk/lkm/$lkm" >&2
	fi
done

echo "==> native boot patcher"
AGE_PLATFORM_NAME="${AGE_PLATFORM:-plr110}"
PLATFORM_FILE="$ROOT/platforms/$AGE_PLATFORM_NAME.mk"
if [ ! -f "$PLATFORM_FILE" ]; then
	echo "missing platform config: $PLATFORM_FILE" >&2
	exit 1
fi
PLATFORM_VARS="$(python3 - "$PLATFORM_FILE" <<'PY'
import re
import sys

values = {}
with open(sys.argv[1], encoding="utf-8") as handle:
	for line in handle:
		match = re.match(r"^\s*([A-Za-z_][A-Za-z0-9_]*)\s*:?=\s*([^\s#]+)", line)
		if match:
			values[match.group(1)] = match.group(2)
for key, default in (
	("KERNEL_BASE_ADDR", "0xA8000000"),
	("AGE_LOAD_ADDR", "0xAC000000"),
	("MAX_KERNEL_SIZE", "0x04000000"),
):
	print("%s=%s" % (key, values.get(key, default)))
PY
)"
KERNEL_BASE_ADDR="$(printf '%s\n' "$PLATFORM_VARS" | sed -n 's/^KERNEL_BASE_ADDR=//p')"
AGE_LOAD_ADDR="$(printf '%s\n' "$PLATFORM_VARS" | sed -n 's/^AGE_LOAD_ADDR=//p')"
MAX_KERNEL_SIZE="$(printf '%s\n' "$PLATFORM_VARS" | sed -n 's/^MAX_KERNEL_SIZE=//p')"

OUTER_SHELL_SRC="${OUTER_SHELL:-$ROOT/outer_shell.bin}"
INNER_SHELL_SRC="${INNER_SHELL:-$ROOT/inner_shell.bin}"
NEED_PAYLOAD=0
if [ ! -f "$OUTER_SHELL_SRC" ] || [ ! -f "$INNER_SHELL_SRC" ]; then
	NEED_PAYLOAD=1
elif [ -z "${OUTER_SHELL:-}" ] && [ -z "${INNER_SHELL:-}" ]; then
	if ! grep -q "^PLATFORM=$AGE_PLATFORM_NAME$" "$ROOT/.build/platform-config" 2>/dev/null; then
		NEED_PAYLOAD=1
	fi
fi
if [ "$NEED_PAYLOAD" -eq 1 ]; then
	echo "==> build AGE shell payload ($AGE_PLATFORM_NAME)"
	make -C "$ROOT" PLATFORM="$AGE_PLATFORM_NAME" outer_shell.bin inner_shell.bin
fi

mkdir -p "$OUT/lib/arm64-v8a" "$OUT/agebootpatch"
PAYLOAD_ASM="$OUT/agebootpatch/payload.S"
python3 - "$OUTER_SHELL_SRC" "$INNER_SHELL_SRC" "$PAYLOAD_ASM" <<'PY'
import sys

outer, inner, output = sys.argv[1:4]


def quote(path):
	return path.replace("\\", "\\\\").replace('"', '\\"')


with open(output, "w", encoding="utf-8") as handle:
	handle.write("    .section .rodata\n")
	for name, path in (
		("agebootpatch_outer_shell", outer),
		("agebootpatch_inner_shell", inner),
	):
		handle.write("    .p2align 2\n")
		handle.write("    .global %s\n" % name)
		handle.write("%s:\n" % name)
		handle.write('    .incbin "%s"\n' % quote(path))
		handle.write("    .global %s_end\n" % name)
		handle.write("%s_end:\n" % name)
PY

"$CC" --target=aarch64-linux-android30 -shared -fPIC -O2 \
        -Wall -Wextra -Werror \
        -DAGEBOOTPATCH_EMBEDDED_PAYLOAD=1 \
        -DAGEBOOTPATCH_DEFAULT_KERNEL_BASE="${KERNEL_BASE_ADDR}ULL" \
        -DAGEBOOTPATCH_DEFAULT_AGE_LOAD_ADDR="${AGE_LOAD_ADDR}ULL" \
        -DAGEBOOTPATCH_DEFAULT_KERNEL_WINDOW="${MAX_KERNEL_SIZE}ULL" \
        -I "$ROOT/host/age-bootpatch" -I "$ROOT/include" -I "$ROOT" \
        "$ROOT/host/age-bootpatch/agebootpatch.c" \
        "$ROOT/host/age-bootpatch/agebootpatch_jni.c" \
        "$ROOT/host/age-bootpatch/agesa_jni.c" \
        "$PAYLOAD_ASM" \
        -o "$OUT/lib/arm64-v8a/libagebootpatch.so" \
        -Wl,-soname,libagebootpatch.so

echo "==> aapt2 compile"
"$BT/aapt2" compile --dir "$ROOT/host/age-apk/res" -o "$OUT/res.zip"

echo "==> aapt2 link (gen R.java)"
mkdir -p "$OUT/gen"
"$BT/aapt2" link -o "$OUT/base.apk" \
	-I "$PLATFORM" \
	--manifest "$ROOT/host/age-apk/AndroidManifest.xml" \
	-A "$OUT/assets" \
	"$OUT/res.zip" \
	--java "$OUT/gen" \
	--min-sdk-version 31 --target-sdk-version 34

echo "==> javac"
javac --release 11 -classpath "$PLATFORM" -d "$OUT/classes" \
	$(find "$ROOT/host/age-apk/src" "$OUT/gen" -name '*.java')

echo "==> d8"
"$BT/d8" --min-api 31 --lib "$PLATFORM" --output "$OUT" \
	$(find "$OUT/classes" -name '*.class')

echo "==> aapt2 compile"
"$BT/aapt2" compile --dir "$ROOT/host/age-apk/res" -o "$OUT/res.zip"

echo "==> aapt2 link"
"$BT/aapt2" link -o "$OUT/base.apk" \
	-I "$PLATFORM" \
	--manifest "$ROOT/host/age-apk/AndroidManifest.xml" \
	-A "$OUT/assets" \
	"$OUT/res.zip" \
	--min-sdk-version 31 --target-sdk-version 34

echo "==> package dex and native lib"
python3 - "$OUT/base.apk" "$OUT/classes.dex" \
	"$OUT/lib/arm64-v8a/libagebootpatch.so" <<'PY'
import sys
import zipfile

apk, dex, native_lib = sys.argv[1:4]
with zipfile.ZipFile(apk, 'a') as archive:
    archive.writestr('classes.dex', open(dex, 'rb').read(),
                     compress_type=zipfile.ZIP_DEFLATED)
    archive.write(native_lib, 'lib/arm64-v8a/libagebootpatch.so',
                  compress_type=zipfile.ZIP_STORED)
PY

echo "==> zipalign"
"$BT/zipalign" -f 4 "$OUT/base.apk" "$OUT/aligned.apk"

if [ ! -f "$KEYSTORE" ]; then
	echo "==> keystore"
	keytool -genkeypair -keystore "$KEYSTORE" \
		-storepass android -keypass android -alias age -keyalg RSA \
		-keysize 2048 -validity 10000 -dname "CN=AGE Controller"
fi

echo "==> apksigner"
"$BT/apksigner" sign --ks "$KEYSTORE" --ks-pass pass:android \
	--key-pass pass:android --out "$APK" "$OUT/aligned.apk"

ls -l "$APK"
echo "built: $APK"
