#!/bin/sh
# Host-only checks. Never uploads firmware or connects to a camera/controller.
set -eu
TEST_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if [ -n "${CXX:-}" ]; then
  TEST_CXX=$CXX
elif command -v clang++ >/dev/null 2>&1; then
  TEST_CXX=clang++
else
  TEST_CXX=g++
fi
TEST_BUILD=$(mktemp -d "${TMPDIR:-/tmp}/auv-host-tests.XXXXXX")
trap 'rm -f "$TEST_BUILD/test_link"; rmdir "$TEST_BUILD"' EXIT HUP INT TERM
"$TEST_CXX" -std=c++17 -Wall -Wextra -Werror -pedantic \
  -I "$TEST_DIR/../libraries/AuvLink/src" \
  "$TEST_DIR/test_link.cpp" -o "$TEST_BUILD/test_link"
"$TEST_BUILD/test_link"
PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s "$TEST_DIR" -p 'test_*.py' -v
if [ -n "${NODE:-}" ]; then
  TEST_NODE=$NODE
elif command -v node >/dev/null 2>&1; then
  TEST_NODE=node
else
  TEST_NODE=
fi
if [ -n "$TEST_NODE" ]; then
  "$TEST_NODE" "$TEST_DIR/ui_test.js"
  "$TEST_NODE" "$TEST_DIR/commissioning_ui_test.js"
  "$TEST_NODE" "$TEST_DIR/operating_ui_test.js"
else
  echo 'SKIP browser tests: install Node.js or set NODE to its executable.'
fi
