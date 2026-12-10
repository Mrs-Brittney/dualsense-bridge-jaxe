#!/bin/bash
# Builds and runs the host-side unit tests (any Linux/macOS/WSL box with g++ or clang++).
set -e
cd "$(dirname "$0")"
CXX=${CXX:-g++}
"$CXX" -std=c++17 -O2 -Wall -Wextra -o "${TMPDIR:-/tmp}/dsb_core_tests" core_tests.cpp
"${TMPDIR:-/tmp}/dsb_core_tests"
