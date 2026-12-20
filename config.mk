# Compiler commands used by make test.

# Run the official RV32 codegen tests by default.
# Override FILTER and STAGE on the command line to select another suite.
FILTER ?= official:codegen
STAGE ?= codegen

# Optional: build your compiler once before testing. Leave empty if prebuilt.
# Use pre-generated RV32 assembly: the OJ C++ build environment need not have Clang.
BUILD = cmake -S . -B build/cpp && cmake --build build/cpp --parallel 1 \
    && cp scripts/runtime-example.s {runtime}

# Required for semantic tests: exit 0 to accept {source}, 1 to reject it.
SEMANTIC = ./build/cpp/rx_compiler < {source}

# Required for IR tests: write RV32 LLVM IR to {output} (.ll).
IR = ./build/cpp/rx_compiler < {source} > {output}

# Required for codegen/optimization tests: write RV32IM assembly to {output} (.s).
CODEGEN = ./build/cpp/rx_compiler --emit-asm < {source} > {output}

# Required alongside IR/CODEGEN: run RV32IM assembly with the BUILD runtime.
# Keep program output separate from simulator messages and cycle profiles.
RUN = xmake run -P vendor/REIMU reimu --memory=256M --stack=1M \
    -f {output},{runtime} -o {stdout} -p {profile} 1>&2

