# The language runtime: music types, and the sound engine they drive.
# The interpreter and the compiler/CLI will link this too.
add_library(cm7_runtime STATIC
        src/music.c
        src/music_math.c
        src/audio_core.c
        src/synth.c
        src/voice.c
        src/sampler.c
        src/fx.c
        src/source.c
        src/prelude.c
)
target_include_directories(cm7_runtime PUBLIC include)
target_link_libraries(cm7_runtime PUBLIC m)
target_compile_options(cm7_runtime PRIVATE -Wall -Wextra -O2)
# Where songs find the prelude and the engine when they are built.
target_compile_definitions(cm7_runtime PRIVATE
        CM7_INCLUDE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/include"
        CM7_LIB_FILE="$<TARGET_FILE:cm7_runtime>")

# The command-line compiler: cm7 song.cm7 -o song.mp3
add_executable(cm7 tools/cm7.c)
target_link_libraries(cm7 PRIVATE cm7_runtime)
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
