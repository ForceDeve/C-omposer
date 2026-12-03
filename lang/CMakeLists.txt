# The language runtime: music types, and the sound engine they drive.
# The interpreter and the compiler/CLI will link this too.
add_library(cm7_runtime STATIC
        src/music.c
        src/music_math.c
        src/audio_core.c
        src/stream.c
        src/synth.c
        src/voice.c
        src/sampler.c
        src/fx.c
        src/source.c
        src/prelude.c
        src/cm7/lex.c
        src/cm7/parse.c
        src/cm7/check.c
        src/cm7/run.c
        src/cm7/native.c
        src/cm7/api.c
        src/cm7/jit.c
        src/cm7/voices.c
        ${CMAKE_CURRENT_BINARY_DIR}/prelude_text.c
)
target_include_directories(cm7_runtime PUBLIC include)
find_package(PkgConfig REQUIRED)
pkg_check_modules(FFI REQUIRED IMPORTED_TARGET libffi)
target_link_libraries(cm7_runtime PUBLIC m PkgConfig::FFI ${CMAKE_DL_LIBS})

# The standard library, written in Cm7, embedded in the compiler.
add_custom_command(
        OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/prelude_text.c
        COMMAND ${CMAKE_COMMAND} -DIN=${CMAKE_CURRENT_SOURCE_DIR}/lib/prelude.cm7
                -DOUT=${CMAKE_CURRENT_BINARY_DIR}/prelude_text.c -P ${CMAKE_CURRENT_SOURCE_DIR}/embed_prelude.cmake
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/lib/prelude.cm7 ${CMAKE_CURRENT_SOURCE_DIR}/embed_prelude.cmake
        COMMENT "Embedding the Cm7 prelude")

# Programs that run Cm7 code: the interpreter finds library functions by
# name (dlsym), so the whole runtime is linked in and its symbols exported.
add_library(cm7_lang INTERFACE)
target_link_libraries(cm7_lang INTERFACE "$<LINK_LIBRARY:WHOLE_ARCHIVE,cm7_runtime>")
target_link_options(cm7_lang INTERFACE -rdynamic)
target_compile_options(cm7_runtime PRIVATE -Wall -Wextra -O2)
# Where songs find the prelude and the engine when they are built.
target_compile_definitions(cm7_runtime PRIVATE
        CM7_INCLUDE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/include"
        CM7_LIB_FILE="$<TARGET_FILE:cm7_runtime>")

# The command-line compiler: cm7 song.cm7 -o song.mp3
add_executable(cm7 tools/cm7.c)
target_link_libraries(cm7 PRIVATE cm7_lang)
target_compile_options(cm7 PRIVATE -Wall -Wextra)

add_executable(test_music tests/test_music.c)
target_link_libraries(test_music PRIVATE cm7_runtime)
target_compile_options(test_music PRIVATE -Wall -Wextra)
add_test(NAME music COMMAND test_music)

add_executable(test_audio tests/test_audio.c)
target_link_libraries(test_audio PRIVATE cm7_runtime)
target_compile_options(test_audio PRIVATE -Wall -Wextra -O2)
add_test(NAME audio COMMAND test_audio)

# A song written the way the language will look, in plain C for now.
add_executable(demo_song demo/demo_song.c)
target_link_libraries(demo_song PRIVATE cm7_runtime)
target_compile_options(demo_song PRIVATE -Wall -Wextra -O2)

add_executable(test_source tests/test_source.c)
target_link_libraries(test_source PRIVATE cm7_runtime)
target_compile_options(test_source PRIVATE -Wall -Wextra)
add_test(NAME source COMMAND test_source)

add_executable(test_stream tests/test_stream.c)
target_link_libraries(test_stream PRIVATE cm7_lang)
target_compile_options(test_stream PRIVATE -Wall -Wextra)
add_test(NAME stream COMMAND test_stream)

add_executable(test_cm7 tests/test_cm7.c)
target_link_libraries(test_cm7 PRIVATE cm7_lang)
target_compile_options(test_cm7 PRIVATE -Wall -Wextra)
add_test(NAME cm7 COMMAND test_cm7)
