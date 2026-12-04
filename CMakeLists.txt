cmake_minimum_required(VERSION 3.20)
project(C_omposer C)

set(CMAKE_C_STANDARD 23)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Same samples on every x86-64 machine: never fuse a multiply and an add
# (FMA rounds once where the code says twice). See lang/include/cm7math.h.
add_compile_options(-ffp-contract=off)

# lang/   — Cm7, the language: runtime, compiler/CLI (cm7), later the interpreter
# editor/ — C-omposer, the GTK4 editor (uses the interpreter for live mode)
enable_testing()

add_subdirectory(lang)
add_subdirectory(editor)
