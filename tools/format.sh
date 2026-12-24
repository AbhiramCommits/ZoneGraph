#!/usr/bin/env bash
#
# format.sh [--check] - run clang-format over all first-party sources.

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT" || exit 1

FILES=$(find src include tools tests -type f \( -name '*.cc' -o -name '*.h' \) | sort)
if [ -z "$FILES" ]; then
  echo "no source files found"
  exit 0
fi

if [ "${1:-}" = "--check" ]; then
  clang-format --dry-run --Werror $FILES
else
  clang-format -i $FILES
fi
