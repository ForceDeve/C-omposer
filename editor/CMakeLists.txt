find_package(PkgConfig REQUIRED)
pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4)

# Templates live as real files in templates/ and are embedded at build time.
set(TEMPLATE_NAMES basic test_functions)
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
        src/settings.c
        src/sighelp.c
        src/sidebar.c
        src/visuals.c
        src/prefs.c
        ${TEMPLATES_C}
)
target_link_libraries(composer_core PUBLIC PkgConfig::GTK4 cm7_runtime)
target_include_directories(composer_core PUBLIC src)
target_compile_options(composer_core PRIVATE -Wall -Wextra)
target_compile_definitions(composer_core PUBLIC
        COMPOSER_THEME_DIR="${CMAKE_CURRENT_SOURCE_DIR}/themes"
        COMPOSER_ICON_DIR="${CMAKE_CURRENT_SOURCE_DIR}/icons")

add_executable(C_omposer src/main.c)
target_link_libraries(C_omposer PRIVATE composer_core)
target_compile_options(C_omposer PRIVATE -Wall -Wextra)

# Timing of the editor's hot paths (needs a display: xvfb-run works).
add_executable(bench_editor tests/bench_editor.c)
target_link_libraries(bench_editor PRIVATE composer_core)

# The window code itself: tabs, unsaved-changes prompts, closing (needs a display).
add_executable(test_tabs tests/test_tabs.c)
target_link_libraries(test_tabs PRIVATE composer_core)
