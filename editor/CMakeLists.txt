find_package(PkgConfig REQUIRED)
pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4)

# Templates live as real files in templates/ and are embedded at build time.
set(TEMPLATE_NAMES basic test_functions synths showcase)
set(TEMPLATES_C ${CMAKE_CURRENT_BINARY_DIR}/templates_data.c)
set(TEMPLATE_FILES)
foreach(name ${TEMPLATE_NAMES})
    list(APPEND TEMPLATE_FILES ${CMAKE_CURRENT_SOURCE_DIR}/templates/${name}.cm7)
endforeach()
string(REPLACE ";" "\;" TEMPLATE_NAMES_ARG "${TEMPLATE_NAMES}")
add_custom_command(
        OUTPUT ${TEMPLATES_C}
        COMMAND ${CMAKE_COMMAND} -DOUT=${TEMPLATES_C} -DDIR=${CMAKE_CURRENT_SOURCE_DIR}/templates
                "-DNAMES=${TEMPLATE_NAMES_ARG}" -P ${CMAKE_CURRENT_SOURCE_DIR}/embed_templates.cmake
        DEPENDS ${TEMPLATE_FILES} ${CMAKE_CURRENT_SOURCE_DIR}/embed_templates.cmake
        COMMENT "Embedding editor templates")

# Everything but main.c, so tests/benchmarks can drive the real widgets.
add_library(composer_core STATIC
        src/editor.c
        src/completion.c
        src/symbols.c
        src/lexer.c
        src/language.c
        src/theme.c
        src/runner.c
        src/audio_out.c
        src/settings.c
        src/sighelp.c
        src/sidebar.c
        src/visuals.c
        src/prefs.c
        src/runinfo.c
        ${TEMPLATES_C}
)
target_link_libraries(composer_core PUBLIC PkgConfig::GTK4 cm7_lang)
target_include_directories(composer_core PUBLIC src)
# -O2 in every build (like cm7_runtime): drawing, the visualizers and the
# waveform scans are hot, and -O0 Debug builds made them crawl
target_compile_options(composer_core PRIVATE -Wall -Wextra -O2)
target_compile_definitions(composer_core PUBLIC
        COMPOSER_THEME_DIR="${CMAKE_CURRENT_SOURCE_DIR}/themes"
        COMPOSER_ICON_DIR="${CMAKE_CURRENT_SOURCE_DIR}/icons")

add_executable(C_omposer src/main.c)
target_link_libraries(C_omposer PRIVATE composer_core)
target_compile_options(C_omposer PRIVATE -Wall -Wextra -O2)

# Timing of the editor's hot paths (needs a display: xvfb-run works).
add_executable(bench_editor tests/bench_editor.c)
target_link_libraries(bench_editor PRIVATE composer_core)

# The window code itself: tabs, unsaved-changes prompts, closing (needs a display).
add_executable(test_tabs tests/test_tabs.c)
target_link_libraries(test_tabs PRIVATE composer_core)

# Opens a song in the editor, waits for live renders, saves a PNG (needs a display).
add_executable(screenshot tests/screenshot.c)
target_link_libraries(screenshot PRIVATE composer_core)

# Live play end to end: starts at once, the speakers get the compiled
# file's exact samples, ■ stops it (no display or sound card needed).
add_executable(test_live tests/test_live.c)
target_link_libraries(test_live PRIVATE composer_core)
target_compile_definitions(test_live PRIVATE COMPOSER_TEMPLATE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/templates")

# What the "." popup offers, typed into the real editor (needs a display).
add_executable(test_completion tests/test_completion.c)
target_link_libraries(test_completion PRIVATE composer_core)

# `cmake --install` puts the editor, its icon and a menu entry in place, so
# docks/taskbars (Wayland ones especially, which go by the .desktop file)
# show the logo too.
install(TARGETS C_omposer RUNTIME DESTINATION bin)
install(FILES icons/hicolor/scalable/apps/dev.composer.CComposer.svg
        DESTINATION share/icons/hicolor/scalable/apps)
install(FILES data/dev.composer.CComposer.desktop DESTINATION share/applications)
