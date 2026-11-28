cmake_minimum_required(VERSION 3.20)
project(C_omposer C)

set(CMAKE_C_STANDARD 23)
set(CMAKE_C_STANDARD_REQUIRED ON)

# lang/   — Cm7, the language: runtime, compiler/CLI (cm7), later the interpreter
# editor/ — C-omposer, the GTK4 editor (uses the interpreter for live mode)
enable_testing()

add_subdirectory(lang)
add_subdirectory(editor)
