#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
g++ -std=gnu++11 -Wall -Wextra -Werror \
  -I"$ROOT/tests/host/stubs" \
  -I"$ROOT/src" \
  -fsyntax-only "$ROOT/src/MKT_Doctor.cpp"
echo "MKT Doctor host syntax check: PASS"
