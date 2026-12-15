#!/bin/sh
# ./build.sh        builds build/zero
# ./build.sh gpu    also recompiles the code that runs on the GPU (needs Homebrew's LLVM and get_compiler.sh)
set -e
cd "$(dirname "$0")"
mkdir -p build

if [ "$1" = "gpu" ]; then
    LLVM=${LLVM:-/opt/homebrew/opt/llvm}

    # our compiler, from LLVM IR to GB202 machine code
    clang++ -std=c++11 -O1 -g -Wall -Wno-unused-function -Wno-missing-braces -fno-exceptions -fno-rtti \
        -I"$LLVM/include" code/nak_compiler.cpp -o build/nak_compiler \
        -L"$LLVM/lib" -lLLVM -Lcompiler -ltinymesa -Wl,-rpath,@executable_path/../compiler -Wl,-rpath,"$LLVM/lib"

    # LLVM: C++ -> LLVM IR
    "$LLVM/bin/clang++" -x cuda --cuda-device-only --cuda-gpu-arch=sm_90 -nogpuinc -nogpulib \
        -O3 -ffast-math -fno-exceptions -emit-llvm -c code/zero_scene_gpu.cpp -o build/scene.bc

    build/nak_compiler build/scene.bc data/scene.shader
fi

# one translation unit
clang++ -std=c++11 -O2 -g -Wall -Wno-unused-function -Wno-missing-braces -fno-exceptions -fno-rtti \
    code/osx_zero.mm -o build/zero -framework Cocoa -framework IOKit -framework QuartzCore
