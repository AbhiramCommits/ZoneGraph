#!/usr/bin/env bash
#
# lint.sh - run clang-tidy over every first-party translation unit.
#
# Configures a build directory (to produce compile_commands.json and any
# generated headers) and then runs clang-tidy on each TU that lives under
# src/ or tools/.

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT" || exit 1

BUILD="${BUILD:-build-lint}"
ENABLE_GRPC="${ZONEGRAPH_ENABLE_GRPC:-ON}"

# clang-tidy is not always on PATH (macOS Homebrew ships it under llvm/).
CLANG_TIDY="${CLANG_TIDY:-}"
if [ -z "$CLANG_TIDY" ]; then
  if command -v clang-tidy >/dev/null 2>&1; then
    CLANG_TIDY="clang-tidy"
  elif [ -x /opt/homebrew/opt/llvm/bin/clang-tidy ]; then
    CLANG_TIDY="/opt/homebrew/opt/llvm/bin/clang-tidy"
  else
    for candidate in /usr/lib/llvm-*/bin/clang-tidy /usr/bin/clang-tidy-*; do
      if [ -x "$candidate" ]; then
        CLANG_TIDY="$candidate"
        break
      fi
    done
  fi
fi
if [ -z "$CLANG_TIDY" ]; then
  echo "clang-tidy not found (set CLANG_TIDY=/path/to/clang-tidy)" >&2
  exit 1
fi
echo "using ${CLANG_TIDY}"

# On macOS, Homebrew clang-tidy needs the SDK sysroot that the Apple compiler
# finds implicitly, otherwise libc++ headers are not found.
EXTRA_ARGS=()
if [ "$(uname -s)" = "Darwin" ]; then
  SDK_PATH="$(xcrun --show-sdk-path 2>/dev/null || true)"
  if [ -n "$SDK_PATH" ]; then
    EXTRA_ARGS+=(--extra-arg=-isysroot "--extra-arg=${SDK_PATH}")
  fi
fi

cmake -S . -B "$BUILD" -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DZONEGRAPH_BUILD_TESTS=OFF -DZONEGRAPH_ENABLE_GRPC="$ENABLE_GRPC" >/dev/null || exit 1
cmake --build "$BUILD" -j >/dev/null || exit 1

TUS=$(python3 - "$BUILD" <<'PY'
import json, os, sys
build = sys.argv[1]
with open(os.path.join(build, "compile_commands.json")) as handle:
    db = json.load(handle)
seen = set()
for entry in db:
    path = entry["file"]
    if "/src/" not in path and "/tools/" not in path:
        continue
    if path in seen:
        continue
    seen.add(path)
    print(path)
PY
)

status=0
count=0
for file in $TUS; do
  count=$((count + 1))
  if ! "$CLANG_TIDY" -p "$BUILD" --quiet "${EXTRA_ARGS[@]}" "$file"; then
    status=1
  fi
done
echo "clang-tidy: checked $count translation units"
exit "$status"
