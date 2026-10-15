#!/usr/bin/env bash
#
# run_results.sh - builds, tests, soaks, benchmarks and records everything into
# docs/results.txt. This is the only source of numbers quoted in the README.
#
# Usage: tools/run_results.sh [--quick]
#   --quick  skip the two sanitizer builds (much faster; not used for the
#            committed results).

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

OUT="docs/results.txt"
mkdir -p docs
: > "$OUT"

QUICK=0
for arg in "$@"; do
  [ "$arg" = "--quick" ] && QUICK=1
done

OVERALL=0

section() {
  local line
  line="$(printf '=%.0s' $(seq 1 74))"
  {
    echo
    echo "$line"
    echo "$*"
    echo "$line"
  } | tee -a "$OUT"
}

# run_step <label> <command...>
run_step() {
  local label="$1"
  shift
  section "$label"
  echo "\$ $*" | tee -a "$OUT"
  local start end rc
  start=$(date +%s)
  "$@" 2>&1 | tee -a "$OUT"
  rc=${PIPESTATUS[0]}
  end=$(date +%s)
  echo "(exit code $rc, $((end - start))s)" | tee -a "$OUT"
  if [ "$rc" -ne 0 ]; then OVERALL=1; fi
  return 0
}

section "ZoneGraph results"
{
  echo "git revision : $(git rev-parse HEAD 2>/dev/null || echo unknown)"
  echo "git status   : $(git status --porcelain 2>/dev/null | wc -l | tr -d ' ') modified paths"
  echo "generated    : $(date -u '+%Y-%m-%dT%H:%M:%SZ')"
  echo "host         : $(uname -srm)"
  echo "logical CPUs : $(getconf _NPROCESSORS_ONLN 2>/dev/null || echo unknown)"
  echo "cmake        : $(cmake --version | head -1)"
  echo "compiler     : $(${CXX:-c++} --version | head -1)"
  echo "build type   : RelWithDebInfo (-O2 -g)"
} | tee -a "$OUT"

# ---------------------------------------------------------------------------
# 1. Configure + build
# ---------------------------------------------------------------------------
run_step "configure (RelWithDebInfo)" \
  cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
run_step "build" cmake --build build -j

# ---------------------------------------------------------------------------
# 2. Unit + integration tests
# ---------------------------------------------------------------------------
run_step "ctest (unit + integration)" \
  ctest --test-dir build -LE "soak|bench" --output-on-failure

# ---------------------------------------------------------------------------
# 3. Concurrency soak
# ---------------------------------------------------------------------------
run_step "ctest (soak label)" ctest --test-dir build -L soak --output-on-failure
# Run the binary directly too: ctest swallows stdout for passing tests and we
# want the soak counters in this file.
run_step "soak counters" ./build/soak_test

# ---------------------------------------------------------------------------
# 4. Benchmark (also writes docs/benchmarks.md)
# ---------------------------------------------------------------------------
# Run the binary directly so the markdown table lands in this file as well.
run_step "path benchmark" ./build/path_benchmark

# ---------------------------------------------------------------------------
# 5. Sanitizers
# ---------------------------------------------------------------------------
if [ "$QUICK" -eq 0 ]; then
  run_step "configure AddressSanitizer + UBSan" \
    cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=RelWithDebInfo \
      -DZONEGRAPH_ENABLE_ASAN=ON -DZONEGRAPH_ENABLE_GRPC=OFF
  run_step "build (asan)" cmake --build build-asan -j
  run_step "ctest under ASan+UBSan" \
    ctest --test-dir build-asan -LE "bench" --output-on-failure
  run_step "soak under ASan+UBSan" ./build-asan/soak_test

  run_step "configure ThreadSanitizer" \
    cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo \
      -DZONEGRAPH_ENABLE_TSAN=ON -DZONEGRAPH_ENABLE_GRPC=OFF
  run_step "build (tsan)" cmake --build build-tsan -j
  # Direct run first so any TSan report and the soak counters are captured.
  run_step "soak under ThreadSanitizer (direct)" ./build-tsan/soak_test
  run_step "soak under ThreadSanitizer (ctest)" \
    ctest --test-dir build-tsan -L soak --output-on-failure
  run_step "unit tests under ThreadSanitizer" \
    ctest --test-dir build-tsan -LE "soak|bench" --output-on-failure
else
  section "sanitizer builds skipped (--quick)"
fi

# ---------------------------------------------------------------------------
# 6. End-to-end gRPC demo
# ---------------------------------------------------------------------------
section "end-to-end gRPC demo (server + zonegraph_cli)"
DEMO_PORT=50999
if [ -x build/zonegraph_server ] && [ -x build/zonegraph_cli ]; then
  echo "\$ ./build/zonegraph_server --port $DEMO_PORT --vehicles 3" | tee -a "$OUT"
  ./build/zonegraph_server --port "$DEMO_PORT" --vehicles 3 >/tmp/zonegraph_demo_server.log 2>&1 &
  SERVER_PID=$!
  sleep 2
  echo "\$ ./build/zonegraph_cli --server localhost:$DEMO_PORT --command demo" | tee -a "$OUT"
  ./build/zonegraph_cli --server "localhost:$DEMO_PORT" --command demo 2>&1 | tee -a "$OUT"
  CLI_RC=${PIPESTATUS[0]}
  echo "(exit code $CLI_RC)" | tee -a "$OUT"
  [ "$CLI_RC" -ne 0 ] && OVERALL=1
  kill -INT "$SERVER_PID" 2>/dev/null
  wait "$SERVER_PID" 2>/dev/null
  echo "--- server log ---" | tee -a "$OUT"
  cat /tmp/zonegraph_demo_server.log | tee -a "$OUT"
else
  echo "zonegraph_server / zonegraph_cli not built" | tee -a "$OUT"
fi

section "summary"
if [ "$OVERALL" -eq 0 ]; then
  echo "ALL STEPS PASSED" | tee -a "$OUT"
else
  echo "ONE OR MORE STEPS FAILED - see above" | tee -a "$OUT"
fi
echo "wrote $OUT"

exit "$OVERALL"
