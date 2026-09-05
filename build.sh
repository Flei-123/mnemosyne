#!/usr/bin/env bash
# Mnemosyne build. No dependencies beyond a C++17 compiler and pthreads.
set -euo pipefail
cd "$(dirname "$0")"

FLAGS="-std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter -pthread"
mkdir -p build

echo "-- library"
for f in mne_path mne_vfs mne_pack mne_registry; do
    ${CXX:-g++} $FLAGS -Iinclude -Isrc -c src/$f.cpp -o build/$f.o
done
ar rcs build/libmnemosyne.a build/mne_path.o build/mne_vfs.o build/mne_pack.o build/mne_registry.o

echo "-- tools"
${CXX:-g++} $FLAGS -Iinclude tools/mnepack.cpp build/libmnemosyne.a -o build/mnepack

echo "-- tests"
${CXX:-g++} $FLAGS -Iinclude tests/test_mnemosyne.cpp build/libmnemosyne.a -o build/test_mnemosyne

echo "-- examples"
${CXX:-g++} $FLAGS -Iinclude examples/hello_assets.cpp build/libmnemosyne.a -o build/hello_assets

echo "-- ok"
ls -la build/libmnemosyne.a build/test_mnemosyne build/mnepack
