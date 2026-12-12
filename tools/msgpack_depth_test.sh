#!/bin/sh
# msgpack_depth_test 的编译+运行入口（参照 compress_algo_test.sh 模式）。
# 在 Linux / Termux 上直接：sh tools/msgpack_depth_test.sh
set -e
cd "$(dirname "$0")/.."

# build/ 若不存在则建一个（与 cmake -B build 的目录一致，互不干扰）
mkdir -p build

echo "== compiling msgpack_depth_test =="
g++ -std=c++17 -Wall -I application tools/msgpack_depth_test.cpp -o build/msgpack_depth_test

echo "== running =="
./build/msgpack_depth_test
rc=$?

# 构建产物留在 build/（与 cmake 构建产物同目录，后续重新构建会被忽略/覆盖）
exit $rc
