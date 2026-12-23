#!/bin/sh
# Builds dsp.so for Move (aarch64 Linux), tests everything, and packs crate-match-module.tar.gz.
# Needs node, git, `pip install ziglang==0.14.1`, and Schwung's sources: ./build.sh path/to/schwung/src/
set -e
cd "$(dirname "$0")"
mkdir -p build
get() { [ -s "build/$1/.git/FETCH_HEAD" ] || { git init -q "build/$1"; git -C "build/$1" fetch -q --depth 1 "https://github.com/$2.git" "$3"; }; git -C "build/$1" checkout -q FETCH_HEAD; }
get signalsmith-stretch Signalsmith-Audio/signalsmith-stretch 88061fd4eda56a2353c5d65c74aa3f4ccf76f9da
get signalsmith-linear Signalsmith-Audio/linear 7bb1c8f36794d6980080ce817c91f8da8fe56a66
get dr_libs mackron/dr_libs dfbebc36e7a17a0f9511798c1bd77d96f0e74413

ZIG="${PYTHON:-python3} -m ziglang c++ -std=c++17 -O2 -Wall -Wextra -fno-exceptions -fno-rtti -isystem build -isystem build/signalsmith-stretch -isystem build/dr_libs -Isrc"
SO="-shared -fPIC -fvisibility=hidden -Wl,--version-script=src/exports.map src/crate_match.cpp"
# waits for everything started with &, and stops if any of it failed
all() { bad=0; for p in $pids; do wait "$p" || bad=1; done; pids=; }
pids=
$ZIG -target aarch64-linux-gnu.2.17 -s $SO -o crate-match/dsp.so & pids="$pids $!"
$ZIG -target wasm32-wasi -mexec-model=reactor -fvisibility=hidden -Wl,--export-dynamic tests/sim.cpp -o build/sim.wasm & pids="$pids $!"
$ZIG $SO -o build/here.so & pids="$pids $!"
$ZIG tests/native.cpp -o build/native -ldl & pids="$pids $!"
all; [ $bad = 0 ]

# four things side by side: the tests in three parts, and the real threads
for i in 1 2 3; do node tests/test.mjs build/sim.wasm "$1" $i/3 > build/test$i.txt 2>&1 & pids="$pids $!"; done
rm -rf build/samples build/work
node tests/test.mjs write build/samples
build/native build/here.so build/samples build/work > build/test4.txt 2>&1 & pids="$pids $!"
all; cat build/test?.txt; [ $bad = 0 ]
tar --owner=0 --group=0 -czf crate-match-module.tar.gz crate-match
