# Catch2 v3 se resuelve en el CMakeLists.txt raíz.

find_package(nlohmann_json 3.9 REQUIRED)

# Toda prueba que enlaza chatbot_cli_lib lleva este llavero prohibido en lugar del de verdad.
add_library(chatbot_forbidden_key_vault OBJECT forbidden_key_vault.cpp)
target_link_libraries(chatbot_forbidden_key_vault PUBLIC chatbot::core)
chatbot_set_warnings(chatbot_forbidden_key_vault)

add_executable(chatbot_tests
    test_block_actions.cpp
    test_cancel.cpp
    test_clipboard.cpp
    test_code_blocks.cpp
    test_command_menu.cpp
    test_model_picker.cpp
    test_command_parser.cpp
    test_commands.cpp
    test_config.cpp
    test_conversation.cpp
    test_conversation_export.cpp
    test_conversation_list.cpp
    test_conversation_store.cpp
    test_debug_sse.cpp
    test_downloads.cpp
    test_glyphs.cpp
    test_provider_core.cpp
    test_error_mapping.cpp
    test_history.cpp
    test_input_edit.cpp
    test_key_log.cpp
    test_key_store.cpp
    test_models_loader.cpp
    test_model_params.cpp
    test_paste.cpp
    test_provider_settings.cpp
    test_command_line.cpp
    test_approval_keys.cpp
    test_platform.cpp
    test_child_process.cpp
    test_published_date.cpp
    test_redirect.cpp
    test_response.cpp
    test_retries.cpp
    test_request_body.cpp
    test_request_runner.cpp
    test_search_config.cpp
    test_search_context.cpp
    test_search_settings.cpp
    test_session.cpp
    test_sidebar.cpp
    test_sse.cpp
    test_streaming.cpp
    test_system_prompt.cpp
    test_system_prompt_invariants.cpp
    test_tavily_search.cpp
    test_terminal_reply.cpp
    test_tool_call_accumulator.cpp
    test_web_search.cpp)

# moss code -p (code_command.h) y CodeMode (code_mode.h): solo existen con Moss Code; sin él,
# code_command_stub.cpp. code_mode.h usa los tipos de chatbot::code (privada de chatbot_cli_lib).
if(CHATBOT_BUILD_CODE)
    target_sources(chatbot_tests PRIVATE test_code_command.cpp test_code_mode.cpp)
    target_link_libraries(chatbot_tests PRIVATE chatbot::code)
endif()
target_compile_features(chatbot_tests PRIVATE cxx_std_20)
target_include_directories(chatbot_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/core/src)
target_link_libraries(chatbot_tests PRIVATE
    chatbot::core chatbot_cli_lib chatbot_forbidden_key_vault Catch2::Catch2WithMain
    nlohmann_json::nlohmann_json)
# DPAPI sí se prueba de verdad: cifra y abre, sin guardar nada en el sistema.
if(WIN32)
    target_sources(chatbot_tests PRIVATE ${PROJECT_SOURCE_DIR}/core/src/dpapi_cipher.cpp)
    target_link_libraries(chatbot_tests PRIVATE crypt32)
endif()
# Archivos de tests/data (solo lectura).
# cli/src: test_glyphs.cpp revisa que ningún símbolo se escriba fuera de la tabla.
# tools: test_glyphs.cpp compara la lista de check_glyphs.ps1 con la de glyphs.cpp.
target_compile_definitions(chatbot_tests PRIVATE
    CHATBOT_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data"
    CHATBOT_CLI_SOURCE_DIR="${PROJECT_SOURCE_DIR}/cli/src"
    CHATBOT_TOOLS_DIR="${PROJECT_SOURCE_DIR}/tools")

chatbot_set_warnings(chatbot_tests)
chatbot_windows_manifest(chatbot_tests)

add_test(NAME chatbot_tests COMMAND chatbot_tests)

# chatbot::markdown sola: sin el núcleo, sin cli/ y sin FTXUI.
add_executable(chatbot_markdown_tests
    test_markdown.cpp
    test_source_blocks.cpp)
target_compile_features(chatbot_markdown_tests PRIVATE cxx_std_20)
target_include_directories(chatbot_markdown_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(chatbot_markdown_tests PRIVATE chatbot::markdown Catch2::Catch2WithMain)
chatbot_set_warnings(chatbot_markdown_tests)
chatbot_windows_manifest(chatbot_markdown_tests)
add_test(NAME chatbot_markdown_tests COMMAND chatbot_markdown_tests)

# Pruebas de la vista de markdown: dibujan con ftxui::Screen (sin terminal).
# Van aparte para que chatbot_tests no enlace FTXUI.
add_executable(chatbot_ui_tests
    ${PROJECT_SOURCE_DIR}/cli/src/key_events.cpp
    ${PROJECT_SOURCE_DIR}/cli/src/screen_input.cpp
    ${PROJECT_SOURCE_DIR}/cli/src/settings_screen.cpp
    ${PROJECT_SOURCE_DIR}/cli/src/text_area.cpp
    test_screen_input.cpp
    test_settings_screen.cpp
    test_command_menu_view.cpp
    test_model_picker_view.cpp
    test_history_view.cpp
    test_input_box.cpp
    test_input_style.cpp
    test_sidebar_view.cpp
    test_status_line.cpp
    test_symbols_view.cpp
    test_task_list_view.cpp
    test_text_area.cpp
    test_text_edit.cpp
    test_markdown_view.cpp
    test_theme.cpp
    test_title_bar.cpp)
target_compile_features(chatbot_ui_tests PRIVATE cxx_std_20)
target_link_libraries(chatbot_ui_tests PRIVATE
    chatbot_cli_ui chatbot_forbidden_key_vault ftxui::component Catch2::Catch2WithMain nlohmann_json::nlohmann_json)
# Archivos de tests/data (solo lectura).
target_compile_definitions(chatbot_ui_tests PRIVATE
    CHATBOT_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
# La pantalla de Moss Code (code_screen.h) con CodeMode y clientes falsos: solo con Moss Code.
if(CHATBOT_BUILD_CODE)
    target_sources(chatbot_ui_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/cli/src/code_screen.cpp
        ${PROJECT_SOURCE_DIR}/cli/src/prompt_menus.cpp
        ${PROJECT_SOURCE_DIR}/cli/src/settings_binding.cpp
        test_code_screen.cpp)
    target_link_libraries(chatbot_ui_tests PRIVATE chatbot::code)
endif()
chatbot_set_warnings(chatbot_ui_tests)
chatbot_windows_manifest(chatbot_ui_tests)
add_test(NAME chatbot_ui_tests COMMAND chatbot_ui_tests)

# Pegado entre corchetes por una pseudoterminal a chatbot_paste_probe, un App
# mínimo con BracketedPaste como main.cpp: la regresión del parche de FTXUI
# (cmake/patches/, 200 KB) y la salida de emergencia sin 201~. Solo POSIX: el
# parche solo cambia la lectura de POSIX y la prueba usa posix_openpt y fork.
if(NOT WIN32)
    add_executable(chatbot_paste_probe paste_probe.cpp)
    target_compile_features(chatbot_paste_probe PRIVATE cxx_std_20)
    target_link_libraries(chatbot_paste_probe PRIVATE chatbot_cli_lib chatbot_forbidden_key_vault
        ftxui::component)
    chatbot_set_warnings(chatbot_paste_probe)
    target_sources(chatbot_ui_tests PRIVATE test_paste_pty.cpp)
    target_compile_definitions(chatbot_ui_tests PRIVATE
        CHATBOT_PASTE_PROBE="$<TARGET_FILE:chatbot_paste_probe>")
    add_dependencies(chatbot_ui_tests chatbot_paste_probe)
endif()

# Modo portable con el ejecutable real: copia moss junto a un
# moss.portable y lo arranca sin key ni terminal (portable_startup.cmake).
add_test(NAME chatbot_portable_writable
    COMMAND ${CMAKE_COMMAND} -DCHATBOT=$<TARGET_FILE:moss>
        -DWORK=${CMAKE_CURRENT_BINARY_DIR}/portable_writable -DMODE=writable
        -P ${CMAKE_CURRENT_SOURCE_DIR}/portable_startup.cmake)
# Carpeta del programa de solo lectura: solo POSIX (en Windows manda la ACL).
if(NOT WIN32)
    add_test(NAME chatbot_portable_readonly
        COMMAND ${CMAKE_COMMAND} -DCHATBOT=$<TARGET_FILE:moss>
            -DWORK=${CMAKE_CURRENT_BINARY_DIR}/portable_readonly -DMODE=readonly
            -P ${CMAKE_CURRENT_SOURCE_DIR}/portable_startup.cmake)
    set_tests_properties(chatbot_portable_readonly PROPERTIES SKIP_REGULAR_EXPRESSION "SKIP:")
endif()

# La línea de comandos con el ejecutable real (command_line.cmake).
add_test(NAME chatbot_command_line
    COMMAND ${CMAKE_COMMAND} -DCHATBOT=$<TARGET_FILE:moss> -DBUILD_CODE=${CHATBOT_BUILD_CODE}
        -DWORK=${CMAKE_CURRENT_BINARY_DIR}/command_line
        -P ${CMAKE_CURRENT_SOURCE_DIR}/command_line.cmake)

# La versión: VERSION es la única fuente, gui/pubspec.yaml dice la misma y
# cada ejecutable la da con --version (version.cmake).
set(chatbot_version_executables "$<TARGET_FILE:moss>|$<TARGET_FILE:moss-rpc>")
add_test(NAME chatbot_version
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${PROJECT_SOURCE_DIR}
        "-DEXECUTABLES=${chatbot_version_executables}"
        -P ${CMAKE_CURRENT_SOURCE_DIR}/version.cmake)

# Dirección de las dependencias en los #include (include_rules.cmake). La
# segunda revisa que la regla falle de verdad con un árbol de mentira
# (include_rules_check.cmake).
add_test(NAME chatbot_include_rules
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${PROJECT_SOURCE_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/include_rules.cmake)
add_test(NAME chatbot_include_rules_check
    COMMAND ${CMAKE_COMMAND} -DRULES=${CMAKE_CURRENT_SOURCE_DIR}/include_rules.cmake
        -DWORK=${CMAKE_CURRENT_BINARY_DIR}/include_rules_check
        -P ${CMAKE_CURRENT_SOURCE_DIR}/include_rules_check.cmake)
