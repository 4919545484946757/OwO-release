cmake_minimum_required(VERSION 3.25)

project(OwOInputMethod VERSION 0.3.5 LANGUAGES CXX)

include(CTest)
if(WIN32)
    add_executable(owo_compatibility_host WIN32 tools/compatibility/native_host.cpp)
    target_compile_definitions(owo_compatibility_host PRIVATE UNICODE _UNICODE)
    target_link_libraries(owo_compatibility_host PRIVATE user32)
    set(OWO_FRAMEWORK "$ENV{WINDIR}/Microsoft.NET/Framework64/v4.0.30319")
    if(EXISTS "${OWO_FRAMEWORK}/csc.exe")
        file(TO_NATIVE_PATH "${OWO_FRAMEWORK}" OWO_FRAMEWORK_NATIVE)
        file(TO_NATIVE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/tools/compatibility/managed_host.cs" OWO_MANAGED_SOURCE)
        file(TO_NATIVE_PATH "${CMAKE_CURRENT_BINARY_DIR}" OWO_MANAGED_BINARY)
        set(OWO_MANAGED_PLATFORM x64)
        if(CMAKE_SIZEOF_VOID_P EQUAL 4)
            set(OWO_MANAGED_PLATFORM x86)
        endif()
        add_custom_target(owo_managed_compatibility_host
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>"
            COMMAND "${CMAKE_COMMAND}" -E env --unset=LIB "${OWO_FRAMEWORK}/csc.exe" /nologo /target:winexe /platform:${OWO_MANAGED_PLATFORM}
                "/out:${OWO_MANAGED_BINARY}\\$<CONFIG>\\owo_managed_compatibility_host.exe"
                "/r:${OWO_FRAMEWORK_NATIVE}\\System.Windows.Forms.dll" "/r:${OWO_FRAMEWORK_NATIVE}\\System.Drawing.dll"
                "/r:${OWO_FRAMEWORK_NATIVE}\\WPF\\WindowsBase.dll" "/r:${OWO_FRAMEWORK_NATIVE}\\WPF\\PresentationCore.dll"
                "/r:${OWO_FRAMEWORK_NATIVE}\\WPF\\PresentationFramework.dll"
                "/r:${OWO_FRAMEWORK_NATIVE}\\System.Xaml.dll"
                "${OWO_MANAGED_SOURCE}" VERBATIM)
    endif()
endif()
if(WIN32 AND BUILD_TESTING)
    add_executable(owo_compatibility_policy_tests tests/tsf/compatibility_policy_tests.cpp)
    target_include_directories(owo_compatibility_policy_tests PRIVATE include)
    target_compile_features(owo_compatibility_policy_tests PRIVATE cxx_std_20)
    target_link_libraries(owo_compatibility_policy_tests PRIVATE user32 ole32 oleaut32)
    add_test(NAME owo.tsf.compatibility_policy COMMAND owo_compatibility_policy_tests)
    add_executable(owo_candidate_ui_element_tests tests/tsf/candidate_ui_element_tests.cpp)
    target_include_directories(owo_candidate_ui_element_tests PRIVATE include)
    target_compile_features(owo_candidate_ui_element_tests PRIVATE cxx_std_20)
    target_link_libraries(owo_candidate_ui_element_tests PRIVATE ole32 oleaut32 uuid)
    add_test(NAME owo.tsf.candidate_ui_element COMMAND owo_candidate_ui_element_tests)
endif()

# OwO.TSF.dll is an in-process COM server loaded into arbitrary applications.
# A dynamically linked MSVC runtime can bind to an older private copy shipped
# beside the host executable (QQNT, for example), mixing that runtime with the
# toolset used to build OwO. Keep the native dependency closure self-contained
# so host applications cannot substitute MSVCP/VCRUNTIME DLLs.
if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

option(OWO_ENABLE_ONNXRUNTIME "Enable ONNX Runtime only in ModelHost" OFF)
option(OWO_BUILD_DEVELOPER_TOOLS "Build isolated opt-in developer CLI (never part of release payload)" OFF)
set(OWO_ONNXRUNTIME_ROOT "" CACHE PATH "Extracted ONNX Runtime SDK root")
option(OWO_ENABLE_ZLIB "Enable audited raw Deflate extraction in the plugin installer" OFF)
set(OWO_ZLIB_ROOT "" CACHE PATH "Verified zlib 1.3.2 source root")
if(OWO_ENABLE_ZLIB)
    if(NOT EXISTS "${OWO_ZLIB_ROOT}/zlib.h" OR NOT EXISTS "${OWO_ZLIB_ROOT}/CMakeLists.txt")
        message(FATAL_ERROR "OWO_ENABLE_ZLIB requires verified zlib 1.3.2 sources; run scripts/fetch_zlib.ps1")
    endif()
    file(STRINGS "${OWO_ZLIB_ROOT}/zlib.h" OWO_ZLIB_VERSION_LINE
         REGEX "^#define ZLIB_VERSION \"1\\.3\\.2\"$")
    set(OWO_ZLIB_RECEIPT "${OWO_ZLIB_ROOT}/../source-archive.sha256")
    if(NOT OWO_ZLIB_VERSION_LINE OR NOT EXISTS "${OWO_ZLIB_RECEIPT}")
        message(FATAL_ERROR "zlib source version or verified archive receipt is missing")
    endif()
    file(READ "${OWO_ZLIB_RECEIPT}" OWO_ZLIB_ARCHIVE_SHA256)
    string(STRIP "${OWO_ZLIB_ARCHIVE_SHA256}" OWO_ZLIB_ARCHIVE_SHA256)
    if(NOT OWO_ZLIB_ARCHIVE_SHA256 STREQUAL
       "e8bf55f3017aa181690990cb58a994e77885da140609fc8f94abe9b65d2cae28")
        message(FATAL_ERROR "zlib archive verification receipt does not match the pinned SHA-256")
    endif()
    set(ZLIB_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(ZLIB_BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(ZLIB_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(ZLIB_BUILD_STATIC ON CACHE BOOL "" FORCE)
    set(ZLIB_INSTALL OFF CACHE BOOL "" FORCE)
    add_subdirectory("${OWO_ZLIB_ROOT}" "${CMAKE_CURRENT_BINARY_DIR}/zlib-build" EXCLUDE_FROM_ALL)
endif()
if(OWO_ENABLE_ONNXRUNTIME)
    if(NOT WIN32)
        message(FATAL_ERROR "The first ONNX Runtime slice supports Windows only")
    endif()
    foreach(required_path
            "${OWO_ONNXRUNTIME_ROOT}/include/onnxruntime_cxx_api.h"
            "${OWO_ONNXRUNTIME_ROOT}/bin/onnxruntime.dll"
            "${OWO_ONNXRUNTIME_ROOT}/bin/onnxruntime.lib"
            "${OWO_ONNXRUNTIME_ROOT}/licenses/LICENSE"
            "${OWO_ONNXRUNTIME_ROOT}/licenses/ThirdPartyNotices.txt")
        if(NOT EXISTS "${required_path}")
            message(FATAL_ERROR "Missing ONNX Runtime SDK file: ${required_path}")
        endif()
    endforeach()
    add_library(owo_onnxruntime_runtime SHARED IMPORTED GLOBAL)
    set_target_properties(owo_onnxruntime_runtime PROPERTIES
        IMPORTED_LOCATION "${OWO_ONNXRUNTIME_ROOT}/bin/onnxruntime.dll"
        IMPORTED_IMPLIB "${OWO_ONNXRUNTIME_ROOT}/bin/onnxruntime.lib"
        INTERFACE_INCLUDE_DIRECTORIES "${OWO_ONNXRUNTIME_ROOT}/include")
endif()

add_library(owo_engine STATIC
    src/engine/binary_lexicon.cpp
    src/engine/candidate_generator.cpp
    src/engine/candidate_partition.cpp
    src/engine/candidate_scoring.cpp
    src/engine/symbol_composition.cpp
    src/engine/composition_candidate_provider.cpp
    src/engine/candidate_scheduler.cpp
    src/engine/full_pinyin_schema.cpp
    src/engine/exact_code_schema.cpp
    src/engine/input_method_provider.cpp
    src/engine/input_method_composition.cpp
    src/engine/lexicon_candidate_provider.cpp
    src/engine/parse_candidate_sources.cpp
    src/engine/lexicon.cpp
    src/engine/indexed_lexicon.cpp
    src/engine/language_model.cpp
    src/engine/rime_lmdg.cpp
    src/engine/user_frequency.cpp
    src/engine/managed_dictionary.cpp
    src/engine/user_lexicon_editor.cpp
)
target_include_directories(owo_engine PUBLIC include)
target_compile_features(owo_engine PUBLIC cxx_std_20)
if(MSVC)
    target_compile_options(owo_engine PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(owo_engine PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_library(owo_protocol STATIC
    src/protocol/envelope.cpp
    src/protocol/messages.cpp
)
target_include_directories(owo_protocol PUBLIC include)
target_compile_features(owo_protocol PUBLIC cxx_std_20)

if(MSVC)
    target_compile_options(owo_protocol PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(owo_protocol PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_library(owo_agent STATIC src/agent/agent_protocol.cpp src/agent/agent_pipe.cpp)
target_include_directories(owo_agent PUBLIC include)
target_compile_features(owo_agent PUBLIC cxx_std_20)
if(MSVC)
    target_compile_options(owo_agent PRIVATE /W4 /permissive- /utf-8 /EHsc)
else()
    target_compile_options(owo_agent PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_library(owo_model STATIC
    src/model/libime_backend.cpp
    src/model/stanza_backend.cpp
    src/model/model_assets.cpp
    src/model/model_backend.cpp
    src/model/model_inference.cpp
    src/model/model_protocol.cpp
)
target_include_directories(owo_model PUBLIC include)
target_compile_features(owo_model PUBLIC cxx_std_20)
if(WIN32)
    target_link_libraries(owo_model PUBLIC bcrypt)
endif()

add_library(owo_config STATIC
    src/config/config_monitor.cpp
    src/config/config_paths.cpp
    src/config/config_store.cpp
)
target_include_directories(owo_config PUBLIC include)
target_compile_features(owo_config PUBLIC cxx_std_20)
if(WIN32)
    target_link_libraries(owo_config PUBLIC shell32 ole32)
endif()

add_library(owo_plugin STATIC
    src/plugin/candidate_theme.cpp
    src/plugin/unicode_palette.cpp
    src/plugin/package_archive.cpp
    src/plugin/package_extraction.cpp
    src/plugin/plugin_manifest.cpp
    src/plugin/package_signature.cpp
    src/plugin/plugin_installer.cpp
    src/plugin/plugin_authorization_store.cpp
    src/plugin/plugin_host.cpp
    src/plugin/plugin_sandbox.cpp
    src/plugin/plugin_store.cpp
)
target_include_directories(owo_plugin PUBLIC include)
target_compile_features(owo_plugin PUBLIC cxx_std_20)
if(WIN32)
    target_link_libraries(owo_plugin PUBLIC advapi32 bcrypt crypt32 ole32 userenv)
endif()

add_library(owo_plugin_contract STATIC
    src/plugin/plugin_authorization.cpp
    src/plugin/plugin_pipe.cpp
    src/plugin/plugin_protocol.cpp
)
target_include_directories(owo_plugin_contract PUBLIC include)
target_link_libraries(owo_plugin_contract PUBLIC owo_protocol)
target_compile_features(owo_plugin_contract PUBLIC cxx_std_20)
if(WIN32)
    target_link_libraries(owo_plugin_contract PUBLIC advapi32 bcrypt)
endif()
if(MSVC)
    target_compile_options(owo_plugin_contract PRIVATE /W4 /permissive- /utf-8 /EHsc)
else()
    target_compile_options(owo_plugin_contract PRIVATE -Wall -Wextra -Wpedantic)
endif()
target_link_libraries(owo_plugin PUBLIC owo_plugin_contract)
if(OWO_ENABLE_ZLIB)
    target_compile_definitions(owo_plugin PRIVATE OWO_HAS_ZLIB=1)
    target_link_libraries(owo_plugin PRIVATE ZLIB::ZLIBSTATIC)
endif()

add_library(owo_input_method_protocol STATIC src/plugin/input_method_protocol.cpp)
target_include_directories(owo_input_method_protocol PUBLIC include)
target_link_libraries(owo_input_method_protocol PUBLIC owo_engine)
target_compile_features(owo_input_method_protocol PUBLIC cxx_std_20)
if(MSVC)
    target_compile_options(owo_input_method_protocol PRIVATE /W4 /permissive- /utf-8 /EHsc)
else()
    target_compile_options(owo_input_method_protocol PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_library(owo_input_method_control STATIC src/ipc/input_method_control.cpp)
target_include_directories(owo_input_method_control PUBLIC include)
target_link_libraries(owo_input_method_control PUBLIC owo_protocol)
target_compile_features(owo_input_method_control PUBLIC cxx_std_20)
if(MSVC)
    target_compile_options(owo_input_method_control PRIVATE /W4 /permissive- /utf-8 /EHsc)
else()
    target_compile_options(owo_input_method_control PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_library(owo_core_plugin STATIC src/core/plugin_executor.cpp src/core/input_method_runtime.cpp)
target_include_directories(owo_core_plugin PUBLIC include)
target_link_libraries(owo_core_plugin PUBLIC owo_plugin)
target_link_libraries(owo_core_plugin PUBLIC owo_agent)
target_link_libraries(owo_core_plugin PUBLIC owo_input_method_protocol)
target_compile_features(owo_core_plugin PUBLIC cxx_std_20)
if(MSVC)
    target_compile_options(owo_core_plugin PRIVATE /W4 /permissive- /utf-8 /EHsc)
else()
    target_compile_options(owo_core_plugin PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(WIN32)
    add_executable(owo_example_input_method_plugin plugins/input-method-example/src/main.cpp)
    target_link_libraries(owo_example_input_method_plugin PRIVATE owo_plugin_contract owo_input_method_protocol)
    target_compile_features(owo_example_input_method_plugin PRIVATE cxx_std_20)
    target_compile_options(owo_example_input_method_plugin PRIVATE /W4 /permissive- /utf-8 /EHsc)
    add_executable(owo_example_process_plugin apps/example_process_plugin/main.cpp)
    target_link_libraries(owo_example_process_plugin PRIVATE owo_plugin_contract)
    target_compile_features(owo_example_process_plugin PRIVATE cxx_std_20)
    target_compile_options(owo_example_process_plugin PRIVATE /W4 /permissive- /utf-8 /EHsc)
    add_executable(owo_agent_ipc_plugin plugins/agent-ipc/src/main.cpp)
    target_link_libraries(owo_agent_ipc_plugin PRIVATE owo_plugin_contract owo_agent)
    target_compile_features(owo_agent_ipc_plugin PRIVATE cxx_std_20)
    target_compile_options(owo_agent_ipc_plugin PRIVATE /W4 /permissive- /utf-8 /EHsc)
    add_executable(owo_agent_mock apps/agent_mock/main.cpp)
    target_link_libraries(owo_agent_mock PRIVATE owo_agent advapi32)
    target_compile_features(owo_agent_mock PRIVATE cxx_std_20)
    target_compile_options(owo_agent_mock PRIVATE /W4 /permissive- /utf-8 /EHsc)
endif()
if(MSVC)
    target_compile_options(owo_plugin PRIVATE /W4 /permissive- /utf-8 /EHsc)
else()
    target_compile_options(owo_plugin PRIVATE -Wall -Wextra -Wpedantic)
endif()
if(MSVC)
    target_compile_options(owo_config PRIVATE /W4 /permissive- /utf-8 /EHsc)
else()
    target_compile_options(owo_config PRIVATE -Wall -Wextra -Wpedantic)
endif()
if(MSVC)
    target_compile_options(owo_model PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(owo_model PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(WIN32)
    add_executable(owo_config_shell apps/config_shell/main.cpp)
    target_link_libraries(owo_config_shell PRIVATE owo_config owo_ipc)
    target_compile_features(owo_config_shell PRIVATE cxx_std_20)
    target_compile_options(owo_config_shell PRIVATE /W4 /permissive- /utf-8 /EHsc)

    add_executable(owo_plugin_shell apps/plugin_shell/main.cpp)
    target_link_libraries(owo_plugin_shell PRIVATE owo_plugin owo_core_plugin)
    target_compile_features(owo_plugin_shell PRIVATE cxx_std_20)
    target_compile_options(owo_plugin_shell PRIVATE /W4 /permissive- /utf-8 /EHsc)

    add_library(owo_ipc STATIC src/ipc/named_pipe.cpp src/ipc/input_method_server.cpp src/ipc/input_method_client.cpp src/ipc/user_lexicon_management.cpp)
    target_include_directories(owo_ipc PUBLIC include)
    target_link_libraries(owo_ipc PUBLIC owo_protocol owo_engine owo_model owo_config)
    target_link_libraries(owo_ipc PRIVATE owo_agent owo_core_plugin owo_input_method_control)
    target_link_libraries(owo_ipc PRIVATE advapi32 oleaut32)
    target_compile_features(owo_ipc PUBLIC cxx_std_20)
    target_compile_definitions(owo_ipc PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    if(MSVC)
        target_compile_options(owo_ipc PRIVATE /W4 /permissive- /utf-8 /EHsc)
    endif()

    add_executable(owo_core_service apps/core_service/main.cpp)
    target_link_libraries(owo_core_service PRIVATE owo_ipc owo_core_plugin)
    target_compile_features(owo_core_service PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_core_service PRIVATE /W4 /permissive- /utf-8 /EHsc)
    endif()

    add_executable(owo_runtime_launcher WIN32 apps/runtime_launcher/main.cpp)
    target_compile_features(owo_runtime_launcher PRIVATE cxx_std_20)
    target_compile_definitions(owo_runtime_launcher PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX
                                                           UNICODE _UNICODE)
    if(MSVC)
        target_compile_options(owo_runtime_launcher PRIVATE /W4 /permissive- /utf-8 /EHsc)
    endif()

    add_executable(owo_ipc_shell apps/ipc_shell/main.cpp)
    target_link_libraries(owo_ipc_shell PRIVATE owo_ipc)
    target_compile_features(owo_ipc_shell PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_ipc_shell PRIVATE /W4 /permissive- /utf-8)
    endif()

    add_executable(owo_model_host apps/model_host/main.cpp)
    target_link_libraries(owo_model_host PRIVATE owo_ipc)
    if(OWO_ENABLE_ONNXRUNTIME)
        add_library(owo_model_onnxruntime STATIC src/model/onnxruntime_session.cpp)
        target_include_directories(owo_model_onnxruntime PUBLIC include)
        target_compile_features(owo_model_onnxruntime PUBLIC cxx_std_20)
        target_compile_definitions(owo_model_onnxruntime PUBLIC OWO_HAS_ONNXRUNTIME=1)
        target_link_libraries(owo_model_onnxruntime PUBLIC owo_model PRIVATE owo_onnxruntime_runtime)
        if(MSVC)
            target_compile_options(owo_model_onnxruntime PRIVATE /W4 /permissive- /utf-8 /EHsc)
        endif()
        target_link_libraries(owo_model_host PRIVATE owo_model_onnxruntime)
        target_compile_definitions(owo_model_host PRIVATE OWO_HAS_ONNXRUNTIME=1)
        add_custom_command(TARGET owo_model_host POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:owo_onnxruntime_runtime> $<TARGET_FILE_DIR:owo_model_host>
            COMMAND ${CMAKE_COMMAND} -E make_directory
                    $<TARGET_FILE_DIR:owo_model_host>/licenses/onnxruntime
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${OWO_ONNXRUNTIME_ROOT}/licenses/LICENSE"
                    $<TARGET_FILE_DIR:owo_model_host>/licenses/onnxruntime/LICENSE
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${OWO_ONNXRUNTIME_ROOT}/licenses/ThirdPartyNotices.txt"
                    $<TARGET_FILE_DIR:owo_model_host>/licenses/onnxruntime/ThirdPartyNotices.txt)

        add_executable(owo_model_benchmark benchmarks/model_benchmark.cpp)
        target_link_libraries(owo_model_benchmark PRIVATE owo_model_onnxruntime psapi)
        target_compile_features(owo_model_benchmark PRIVATE cxx_std_20)
        target_compile_options(owo_model_benchmark PRIVATE /W4 /permissive- /utf-8 /EHsc)
        add_custom_command(TARGET owo_model_benchmark POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:owo_onnxruntime_runtime>
                    $<TARGET_FILE_DIR:owo_model_benchmark>)
    endif()
    target_compile_features(owo_model_host PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_model_host PRIVATE /W4 /permissive- /utf-8)
    endif()

    add_executable(owo_model_shell apps/model_shell/main.cpp)
    target_link_libraries(owo_model_shell PRIVATE owo_ipc)
    target_compile_features(owo_model_shell PRIVATE cxx_std_20)
    target_compile_definitions(owo_model_shell PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
    if(MSVC)
        target_compile_options(owo_model_shell PRIVATE /W4 /permissive- /utf-8)
    endif()

    add_library(owo_tsf SHARED
        src/tsf/owo_tsf.def
        src/tsf/dll_main.cpp
        src/tsf/pinyin_cursor.cpp
        src/tsf/text_service.cpp
        src/tsf/selection_assistant.cpp
        src/tsf/input_method_context.cpp
    )
    target_include_directories(owo_tsf PRIVATE include src/tsf)
    target_compile_features(owo_tsf PRIVATE cxx_std_20)
    target_compile_definitions(owo_tsf PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
    target_link_libraries(owo_tsf PRIVATE owo_ipc owo_plugin owo_agent ole32 oleaut32 advapi32 uuid user32
                                             gdi32 d2d1 dwrite dwmapi)
    set_target_properties(owo_tsf PROPERTIES OUTPUT_NAME "OwO.TSF")
    if(MSVC)
        target_compile_options(owo_tsf PRIVATE /W4 /permissive- /utf-8)
    endif()

    add_executable(owo_tsf_profile_check tools/tsf_profile_check.cpp)
    target_include_directories(owo_tsf_profile_check PRIVATE include)
    target_compile_features(owo_tsf_profile_check PRIVATE cxx_std_20)
    target_compile_definitions(owo_tsf_profile_check PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(owo_tsf_profile_check PRIVATE ole32 uuid)
    if(MSVC)
        target_compile_options(owo_tsf_profile_check PRIVATE /W4 /permissive- /utf-8)
    endif()

endif()

add_executable(owo_lexicon_compiler tools/lexicon_compiler/main.cpp)
target_link_libraries(owo_lexicon_compiler PRIVATE owo_engine)
if(WIN32)
    target_link_libraries(owo_lexicon_compiler PRIVATE bcrypt)
endif()

add_executable(owo_lexicon_merge tools/lexicon_merge/main.cpp)
target_link_libraries(owo_lexicon_merge PRIVATE owo_engine)
target_compile_features(owo_lexicon_merge PRIVATE cxx_std_20)
if(MSVC)
    target_compile_options(owo_lexicon_merge PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(owo_lexicon_merge PRIVATE -Wall -Wextra -Wpedantic)
endif()
target_compile_features(owo_lexicon_compiler PRIVATE cxx_std_20)
if(MSVC)
    target_compile_options(owo_lexicon_compiler PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(owo_lexicon_compiler PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_executable(owo_engine_benchmark benchmarks/engine_benchmark.cpp)
target_link_libraries(owo_engine_benchmark PRIVATE owo_engine)
target_compile_features(owo_engine_benchmark PRIVATE cxx_std_20)
if(WIN32 AND OWO_BUILD_DEVELOPER_TOOLS)
    add_executable(owo_dev_cli apps/dev_cli/main.cpp apps/dev_cli/batch_evaluation.cpp)
    target_link_libraries(owo_dev_cli PRIVATE owo_ipc owo_core_plugin owo_config owo_agent bcrypt)
    target_compile_features(owo_dev_cli PRIVATE cxx_std_20)
    target_compile_definitions(owo_dev_cli PRIVATE OWO_DEVELOPER_TOOLS=1 WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(owo_dev_cli PRIVATE /W4 /permissive- /utf-8 /EHsc)
    if(BUILD_TESTING)
        add_test(NAME owo.dev_cli.batch
            COMMAND powershell.exe -NoProfile -ExecutionPolicy Bypass -File
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/cli/batch_evaluation_contract.ps1
                -Cli $<TARGET_FILE:owo_dev_cli> -Parent ${CMAKE_CURRENT_BINARY_DIR}
                -Repo ${CMAKE_CURRENT_SOURCE_DIR})
        set_tests_properties(owo.dev_cli.batch PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
        foreach(mode contract plugins)
            add_test(NAME owo.dev_cli.${mode}
                COMMAND powershell.exe -NoProfile -ExecutionPolicy Bypass -File
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/cli/dev_cli_contract.ps1
                    -Cli $<TARGET_FILE:owo_dev_cli> -Parent ${CMAKE_CURRENT_BINARY_DIR}
                    -Repo ${CMAKE_CURRENT_SOURCE_DIR} -Mode ${mode}
                    -ProcessPlugin $<TARGET_FILE:owo_example_process_plugin>
                    -SchemePlugin $<TARGET_FILE:owo_example_input_method_plugin>)
            set_tests_properties(owo.dev_cli.${mode} PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE)
        endforeach()
    endif()
endif()
if(WIN32)
    add_executable(owo_candidate_ipc_benchmark benchmarks/candidate_ipc_benchmark.cpp)
    add_executable(owo_candidate_pipeline_benchmark benchmarks/candidate_pipeline_benchmark.cpp)
    target_link_libraries(owo_candidate_pipeline_benchmark PRIVATE owo_ipc)
    target_compile_features(owo_candidate_pipeline_benchmark PRIVATE cxx_std_20)
    target_compile_definitions(owo_candidate_pipeline_benchmark PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    add_executable(owo_libime_batch_benchmark benchmarks/libime_batch_benchmark.cpp)
    target_include_directories(owo_libime_batch_benchmark PRIVATE include)
    target_compile_features(owo_libime_batch_benchmark PRIVATE cxx_std_20)
    target_compile_definitions(owo_libime_batch_benchmark PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    if(MSVC)
        target_compile_options(owo_candidate_pipeline_benchmark PRIVATE /W4 /permissive- /utf-8)
        target_compile_options(owo_libime_batch_benchmark PRIVATE /W4 /permissive- /utf-8)
    endif()
    target_link_libraries(owo_candidate_ipc_benchmark PRIVATE owo_ipc)
    target_compile_features(owo_candidate_ipc_benchmark PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_definitions(owo_candidate_ipc_benchmark PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        target_compile_options(owo_candidate_ipc_benchmark PRIVATE /W4 /permissive- /utf-8)
    endif()
    if(BUILD_TESTING)
        add_test(NAME owo.ipc.candidate_latency_probe COMMAND owo_candidate_ipc_benchmark --self-test --samples 2)
        set_tests_properties(owo.ipc.candidate_latency_probe PROPERTIES TIMEOUT 20)
    endif()
endif()
if(MSVC)
    target_compile_definitions(owo_engine_benchmark PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_options(owo_engine_benchmark PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(owo_engine_benchmark PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_executable(owo_candidate_budget_benchmark
    benchmarks/candidate_budget_benchmark.cpp)
target_link_libraries(owo_candidate_budget_benchmark PRIVATE owo_engine)
target_compile_features(owo_candidate_budget_benchmark PRIVATE cxx_std_20)
if(MSVC)
    target_compile_options(owo_candidate_budget_benchmark PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(owo_candidate_budget_benchmark PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_executable(owo_exact_provider_benchmark
    benchmarks/exact_provider_benchmark.cpp)
target_link_libraries(owo_exact_provider_benchmark PRIVATE owo_engine)
target_compile_features(owo_exact_provider_benchmark PRIVATE cxx_std_20)
if(MSVC)
    target_compile_options(owo_exact_provider_benchmark PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(owo_exact_provider_benchmark PRIVATE -Wall -Wextra -Wpedantic)
endif()

add_executable(owo_parse_shadow_benchmark
    benchmarks/parse_shadow_benchmark.cpp)
target_link_libraries(owo_parse_shadow_benchmark PRIVATE owo_engine)
target_compile_features(owo_parse_shadow_benchmark PRIVATE cxx_std_20)
if(MSVC)
    target_compile_options(owo_parse_shadow_benchmark PRIVATE /W4 /permissive- /utf-8)
else()
    target_compile_options(owo_parse_shadow_benchmark PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(BUILD_TESTING)
    add_executable(owo_input_method_composition_tests tests/engine/input_method_composition_tests.cpp)
    target_link_libraries(owo_input_method_composition_tests PRIVATE owo_engine)
    target_compile_features(owo_input_method_composition_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_input_method_composition_tests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME owo.engine.input_method_composition COMMAND owo_input_method_composition_tests)
    add_executable(owo_input_scheme_picker_tests tests/tsf/input_scheme_picker_tests.cpp)
    target_include_directories(owo_input_scheme_picker_tests PRIVATE include)
    target_compile_features(owo_input_scheme_picker_tests PRIVATE cxx_std_20)
    add_test(NAME owo.tsf.input_scheme_picker COMMAND owo_input_scheme_picker_tests)
    add_executable(owo_game_window_policy_tests tests/tsf/game_window_policy_tests.cpp)
    target_include_directories(owo_game_window_policy_tests PRIVATE include)
    target_compile_features(owo_game_window_policy_tests PRIVATE cxx_std_20)
    add_test(NAME owo.tsf.game_window_policy COMMAND owo_game_window_policy_tests)
    add_executable(owo_input_method_control_tests tests/ipc/input_method_control_tests.cpp)
    target_link_libraries(owo_input_method_control_tests PRIVATE owo_input_method_control)
    target_compile_features(owo_input_method_control_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_input_method_control_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    endif()
    add_test(NAME owo.ipc.input_method_control COMMAND owo_input_method_control_tests)
    add_executable(owo_input_method_runtime_tests tests/core/input_method_runtime_tests.cpp)
    target_link_libraries(owo_input_method_runtime_tests PRIVATE owo_core_plugin)
    target_include_directories(owo_input_method_runtime_tests PRIVATE plugins/input-method-example/src)
    target_compile_features(owo_input_method_runtime_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_input_method_runtime_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    endif()
    add_test(NAME owo.core.input_method_runtime COMMAND owo_input_method_runtime_tests)
    add_executable(owo_input_method_provider_tests tests/engine/input_method_provider_tests.cpp)
    target_link_libraries(owo_input_method_provider_tests PRIVATE owo_engine)
    target_compile_features(owo_input_method_provider_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_input_method_provider_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    endif()
    add_test(NAME owo.engine.input_method_provider COMMAND owo_input_method_provider_tests)
    add_executable(owo_agent_protocol_tests tests/agent/agent_protocol_tests.cpp)
    target_link_libraries(owo_agent_protocol_tests PRIVATE owo_agent)
    target_compile_features(owo_agent_protocol_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_agent_protocol_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    endif()
    add_test(NAME owo.agent.protocol COMMAND owo_agent_protocol_tests)
    add_executable(owo_plugin_manifest_tests tests/plugin/plugin_manifest_tests.cpp)
    target_link_libraries(owo_plugin_manifest_tests PRIVATE owo_plugin)
    target_compile_features(owo_plugin_manifest_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_plugin_manifest_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    endif()
    add_test(NAME owo.plugin.manifest COMMAND owo_plugin_manifest_tests
             ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/plugin_manifest_valid.json)
    add_executable(owo_candidate_theme_tests tests/plugin/candidate_theme_tests.cpp)
    target_link_libraries(owo_candidate_theme_tests PRIVATE owo_plugin)
    target_compile_features(owo_candidate_theme_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_candidate_theme_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    endif()
    add_test(NAME owo.plugin.candidate_theme COMMAND owo_candidate_theme_tests
             ${CMAKE_CURRENT_BINARY_DIR}/candidate-theme-test
             ${CMAKE_CURRENT_SOURCE_DIR}/plugins/candidate-glass/resources/candidate.theme)
    add_executable(owo_unicode_palette_tests tests/plugin/unicode_palette_tests.cpp)
    target_link_libraries(owo_unicode_palette_tests PRIVATE owo_plugin)
    target_compile_features(owo_unicode_palette_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_unicode_palette_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    endif()
    add_test(NAME owo.plugin.unicode_palette COMMAND owo_unicode_palette_tests
             ${CMAKE_CURRENT_BINARY_DIR}/unicode-palette-test)
    add_executable(owo_plugin_package_tests tests/plugin/package_archive_tests.cpp)
    target_link_libraries(owo_plugin_package_tests PRIVATE owo_plugin)
    target_compile_features(owo_plugin_package_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_plugin_package_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    endif()
    add_test(NAME owo.plugin.package COMMAND owo_plugin_package_tests
             ${CMAKE_CURRENT_BINARY_DIR}/plugin-package-test.owopkg
             ${CMAKE_CURRENT_BINARY_DIR}/plugin-extraction-test-staging)
    add_executable(owo_plugin_signature_tests tests/plugin/package_signature_tests.cpp)
    target_link_libraries(owo_plugin_signature_tests PRIVATE owo_plugin)
    target_compile_features(owo_plugin_signature_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_plugin_signature_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    endif()
    add_test(NAME owo.plugin.signature COMMAND owo_plugin_signature_tests)
    add_executable(owo_plugin_store_tests tests/plugin/plugin_store_tests.cpp)
    target_link_libraries(owo_plugin_store_tests PRIVATE owo_plugin)
    target_compile_features(owo_plugin_store_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_plugin_store_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    endif()
    add_test(NAME owo.plugin.store COMMAND owo_plugin_store_tests
             ${CMAKE_CURRENT_BINARY_DIR}/plugin-store-test-root)
    if(WIN32)
        add_executable(owo_input_method_process_probe plugins/input-method-example/src/main.cpp)
        target_compile_definitions(owo_input_method_process_probe PRIVATE OWO_INPUT_METHOD_TEST_FAULTS=1)
        target_link_libraries(owo_input_method_process_probe PRIVATE owo_plugin_contract owo_input_method_protocol)
        target_compile_features(owo_input_method_process_probe PRIVATE cxx_std_20)
        target_compile_options(owo_input_method_process_probe PRIVATE /W4 /permissive- /utf-8 /EHsc)
        add_executable(owo_input_method_process_tests tests/core/input_method_process_tests.cpp)
        target_link_libraries(owo_input_method_process_tests PRIVATE owo_core_plugin owo_ipc owo_input_method_control)
        target_include_directories(owo_input_method_process_tests PRIVATE plugins/input-method-example/src)
        target_compile_features(owo_input_method_process_tests PRIVATE cxx_std_20)
        target_compile_options(owo_input_method_process_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
        add_dependencies(owo_input_method_process_tests owo_input_method_process_probe)
        add_test(NAME owo.core.input_method_process COMMAND owo_input_method_process_tests
                 ${CMAKE_CURRENT_BINARY_DIR}/input-method-process-test-store
                 $<TARGET_FILE:owo_input_method_process_probe>)
        set_tests_properties(owo.core.input_method_process PROPERTIES TIMEOUT 30)
        add_test(NAME owo.plugin.shell_empty
                 COMMAND ${CMAKE_COMMAND}
                         -DSHELL=$<TARGET_FILE:owo_plugin_shell>
                         -DROOT=${CMAKE_CURRENT_BINARY_DIR}/plugin-shell-empty-test
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/plugin/plugin_shell_empty.cmake)
    endif()
    add_executable(owo_plugin_installer_tests tests/plugin/plugin_installer_tests.cpp)
    target_link_libraries(owo_plugin_installer_tests PRIVATE owo_plugin)
    target_compile_features(owo_plugin_installer_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_plugin_installer_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    endif()
    add_test(NAME owo.plugin.installer COMMAND owo_plugin_installer_tests
             ${CMAKE_CURRENT_BINARY_DIR}/plugin-installer-test.owopkg
             ${CMAKE_CURRENT_BINARY_DIR}/plugin-installer-test-store)
    add_executable(owo_plugin_contract_tests tests/plugin/plugin_contract_tests.cpp)
    target_link_libraries(owo_plugin_contract_tests PRIVATE owo_plugin_contract)
    target_compile_features(owo_plugin_contract_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_plugin_contract_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    endif()
    add_test(NAME owo.plugin.contract COMMAND owo_plugin_contract_tests)
    add_executable(owo_plugin_sandbox_tests tests/plugin/plugin_sandbox_tests.cpp)
    target_link_libraries(owo_plugin_sandbox_tests PRIVATE owo_plugin onecore ws2_32)
    target_compile_features(owo_plugin_sandbox_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_plugin_sandbox_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    endif()
    add_test(NAME owo.plugin.sandbox COMMAND owo_plugin_sandbox_tests)
    if(WIN32)
        add_executable(owo_plugin_host_tests tests/plugin/plugin_host_tests.cpp)
        target_link_libraries(owo_plugin_host_tests PRIVATE owo_plugin)
        add_dependencies(owo_plugin_host_tests owo_example_process_plugin)
        target_compile_features(owo_plugin_host_tests PRIVATE cxx_std_20)
        target_compile_options(owo_plugin_host_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
        add_test(NAME owo.plugin.host COMMAND owo_plugin_host_tests
                 ${CMAKE_CURRENT_BINARY_DIR}/plugin-host-test-store
                 $<TARGET_FILE:owo_example_process_plugin>)
        add_executable(owo_plugin_full_trust_tests tests/plugin/plugin_full_trust_tests.cpp)
        target_link_libraries(owo_plugin_full_trust_tests PRIVATE owo_plugin)
        add_dependencies(owo_plugin_full_trust_tests owo_example_process_plugin)
        target_compile_features(owo_plugin_full_trust_tests PRIVATE cxx_std_20)
        target_compile_options(owo_plugin_full_trust_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
        add_test(NAME owo.plugin.full_trust COMMAND owo_plugin_full_trust_tests
                 ${CMAKE_CURRENT_BINARY_DIR}/plugin-full-trust-test-store-
                 $<TARGET_FILE:owo_example_process_plugin>)
        set_tests_properties(owo.plugin.full_trust PROPERTIES SKIP_RETURN_CODE 77)
        add_executable(owo_core_plugin_executor_tests tests/core/plugin_executor_tests.cpp)
        target_link_libraries(owo_core_plugin_executor_tests PRIVATE owo_core_plugin)
        add_dependencies(owo_core_plugin_executor_tests owo_example_process_plugin)
        target_compile_features(owo_core_plugin_executor_tests PRIVATE cxx_std_20)
        target_compile_options(owo_core_plugin_executor_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
        add_test(NAME owo.core.plugin_executor COMMAND owo_core_plugin_executor_tests
                 ${CMAKE_CURRENT_BINARY_DIR}/core-plugin-executor-test-store
                 $<TARGET_FILE:owo_example_process_plugin>)
    endif()

    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME owo.model.dataset_schema
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/validate_ranker_dataset.py
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/ranker_dataset_fixture.manifest.json
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/ranker_dataset_fixture.jsonl)
        add_test(NAME owo.model.dataset_rejects_private_telemetry
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/validate_ranker_dataset.py
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/ranker_dataset_private.manifest.json
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/ranker_dataset_fixture.jsonl)
        set_tests_properties(owo.model.dataset_rejects_private_telemetry PROPERTIES WILL_FAIL TRUE)
        add_test(NAME owo.model.dataset_validator_failures
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/model/ranker_dataset_validator_tests.py
                    ${CMAKE_CURRENT_SOURCE_DIR})
        add_test(NAME owo.model.ranker_evaluation
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/evaluate_ranker.py
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/ranker_dataset_fixture.manifest.json
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/ranker_dataset_fixture.jsonl
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/ranker_predictions_fixture.jsonl
                    --split test --minimum-net-accuracy 1.0 --maximum-harmful-regression-rate 0.0)
        add_test(NAME owo.model.ranker_evaluation_failures
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/model/ranker_evaluator_tests.py
                    ${CMAKE_CURRENT_SOURCE_DIR})
        add_test(NAME owo.model.synthetic_ranker_pipeline
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/model/synthetic_ranker_pipeline_tests.py
                    ${CMAKE_CURRENT_SOURCE_DIR})
    endif()

    add_executable(owo_model_backend_tests tests/model/model_backend_tests.cpp)
    target_link_libraries(owo_model_backend_tests PRIVATE owo_model)
    target_compile_features(owo_model_backend_tests PRIVATE cxx_std_20)
    add_test(NAME owo.model.backend COMMAND owo_model_backend_tests)
    add_executable(owo_stanza_tree_tests tests/model/stanza_tree_tests.cpp)
    target_include_directories(owo_stanza_tree_tests PRIVATE src/model)
    target_link_libraries(owo_stanza_tree_tests PRIVATE owo_model)
    if(MSVC)
        target_compile_options(owo_stanza_tree_tests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME owo.model.stanza_tree COMMAND owo_stanza_tree_tests)
    if(WIN32 AND Python3_Interpreter_FOUND)
        add_test(NAME owo.model.stanza_worker
            COMMAND owo_stanza_tree_tests "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/model/stanza_fixture/worker.py"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/model/stanza_fixture")
    endif()
    if(Python3_Interpreter_FOUND)
        add_test(NAME owo.model.stanza_adapter
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/model/stanza_adapter_tests.py"
                "${CMAKE_CURRENT_SOURCE_DIR}")
    endif()
    if(WIN32)
        add_executable(owo_libime_context_tests tests/model/libime_context_tests.cpp)
        target_link_libraries(owo_libime_context_tests PRIVATE owo_model)
        target_compile_features(owo_libime_context_tests PRIVATE cxx_std_20)
        if(MSVC)
            target_compile_options(owo_libime_context_tests PRIVATE /W4 /permissive- /utf-8)
        endif()
    endif()
    add_executable(owo_model_inference_tests tests/model/model_inference_tests.cpp)
    target_link_libraries(owo_model_inference_tests PRIVATE owo_model)
    target_compile_features(owo_model_inference_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_model_inference_tests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME owo.model.inference COMMAND owo_model_inference_tests
             ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/model_fixture.manifest)
    add_executable(owo_model_assets_tests tests/model/model_assets_tests.cpp)
    target_link_libraries(owo_model_assets_tests PRIVATE owo_model)
    target_compile_features(owo_model_assets_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_model_assets_tests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME owo.model.assets COMMAND owo_model_assets_tests
             ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/model_fixture.manifest)
    add_executable(owo_model_protocol_tests tests/model/model_protocol_tests.cpp)
    target_link_libraries(owo_model_protocol_tests PRIVATE owo_model owo_protocol)
    target_compile_features(owo_model_protocol_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_model_protocol_tests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME owo.model.protocol COMMAND owo_model_protocol_tests)

    add_executable(owo_config_store_tests tests/config/config_store_tests.cpp)
    add_executable(owo_symbol_composition_tests tests/engine/symbol_composition_tests.cpp)
    target_link_libraries(owo_symbol_composition_tests PRIVATE owo_engine owo_config)
    target_compile_features(owo_symbol_composition_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_symbol_composition_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    endif()
    add_test(NAME owo.engine.symbol_composition COMMAND owo_symbol_composition_tests)
    if(WIN32)
        add_executable(owo_symbol_composition_contract tests/ipc/symbol_composition_contract.cpp)
        target_link_libraries(owo_symbol_composition_contract PRIVATE owo_ipc)
        target_compile_features(owo_symbol_composition_contract PRIVATE cxx_std_20)
        target_compile_definitions(owo_symbol_composition_contract PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        target_compile_options(owo_symbol_composition_contract PRIVATE /W4 /permissive- /utf-8 /EHsc)
        add_test(NAME owo.ipc.symbol_composition COMMAND owo_symbol_composition_contract
            ${CMAKE_CURRENT_BINARY_DIR}/symbol-composition-contract)
    endif()
    target_link_libraries(owo_config_store_tests PRIVATE owo_config)
    target_compile_features(owo_config_store_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_config_store_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    else()
        target_compile_options(owo_config_store_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME owo.config.store COMMAND owo_config_store_tests
             ${CMAKE_CURRENT_BINARY_DIR}/config-store-test)
    add_executable(owo_config_paths_tests tests/config/config_paths_tests.cpp)
    target_link_libraries(owo_config_paths_tests PRIVATE owo_config)
    target_compile_features(owo_config_paths_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_config_paths_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    endif()
    add_test(NAME owo.config.paths COMMAND owo_config_paths_tests)
    add_executable(owo_config_monitor_tests tests/config/config_monitor_tests.cpp)
    target_link_libraries(owo_config_monitor_tests PRIVATE owo_config)
    target_compile_features(owo_config_monitor_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_config_monitor_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    else()
        target_compile_options(owo_config_monitor_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME owo.config.monitor COMMAND owo_config_monitor_tests
             ${CMAKE_CURRENT_BINARY_DIR}/config-monitor-test)
    if(WIN32)
        add_executable(owo_config_shell_integration tests/config/config_shell_integration.cpp)
        target_compile_features(owo_config_shell_integration PRIVATE cxx_std_20)
        target_compile_definitions(owo_config_shell_integration PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        target_compile_options(owo_config_shell_integration PRIVATE /W4 /permissive- /utf-8 /EHsc)
        add_test(NAME owo.config.shell_integration COMMAND owo_config_shell_integration
                 $<TARGET_FILE:owo_config_shell>
                 ${CMAKE_CURRENT_BINARY_DIR}/config-shell-integration)
    endif()

    add_executable(owo_full_pinyin_tests tests/engine/full_pinyin_schema_tests.cpp)
    target_link_libraries(owo_full_pinyin_tests PRIVATE owo_engine)
    target_compile_features(owo_full_pinyin_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_full_pinyin_tests PRIVATE /W4 /permissive- /utf-8)
    else()
        target_compile_options(owo_full_pinyin_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME owo.engine.full_pinyin COMMAND owo_full_pinyin_tests)

    add_executable(owo_candidate_generator_tests tests/engine/candidate_generator_tests.cpp)
    if(WIN32)
        add_executable(owo_rime_lmdg_tests tests/engine/rime_lmdg_tests.cpp)
        target_link_libraries(owo_rime_lmdg_tests PRIVATE owo_engine)
        target_compile_features(owo_rime_lmdg_tests PRIVATE cxx_std_20)
        if(MSVC)
            target_compile_options(owo_rime_lmdg_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
        endif()
        add_test(NAME owo.engine.rime_lmdg COMMAND owo_rime_lmdg_tests "${CMAKE_CURRENT_BINARY_DIR}/rime-lmdg-test")
    endif()
    target_link_libraries(owo_candidate_generator_tests PRIVATE owo_engine)
    target_compile_features(owo_candidate_generator_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_candidate_generator_tests PRIVATE /W4 /permissive- /utf-8)
    else()
        target_compile_options(owo_candidate_generator_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME owo.engine.candidates COMMAND owo_candidate_generator_tests)
    add_executable(owo_ambiguous_boundary_tests tests/engine/ambiguous_boundary_tests.cpp)
    target_link_libraries(owo_ambiguous_boundary_tests PRIVATE owo_engine)
    target_compile_features(owo_ambiguous_boundary_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_ambiguous_boundary_tests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME owo.engine.ambiguous_boundaries COMMAND owo_ambiguous_boundary_tests)
    add_executable(owo_dictionary_bridge_tests tests/engine/dictionary_bridge_tests.cpp)
    target_link_libraries(owo_dictionary_bridge_tests PRIVATE owo_engine)
    target_compile_features(owo_dictionary_bridge_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_dictionary_bridge_tests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME owo.engine.dictionary_bridges COMMAND owo_dictionary_bridge_tests)
    add_executable(owo_phrase_chain_tests tests/engine/phrase_chain_tests.cpp)
    target_link_libraries(owo_phrase_chain_tests PRIVATE owo_engine)
    target_compile_features(owo_phrase_chain_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_phrase_chain_tests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME owo.engine.phrase_chains COMMAND owo_phrase_chain_tests)
    add_executable(owo_candidate_partition_tests tests/engine/candidate_partition_tests.cpp)
    target_link_libraries(owo_candidate_partition_tests PRIVATE owo_engine)
    target_compile_features(owo_candidate_partition_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_candidate_partition_tests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME owo.engine.candidate_partition COMMAND owo_candidate_partition_tests)
    add_executable(owo_candidate_search_budget_tests tests/engine/candidate_search_budget_tests.cpp)
    target_link_libraries(owo_candidate_search_budget_tests PRIVATE owo_engine)
    target_compile_features(owo_candidate_search_budget_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_candidate_search_budget_tests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME owo.engine.candidate_search_budget COMMAND owo_candidate_search_budget_tests)
    add_executable(owo_lookup_reuse_tests tests/engine/lookup_reuse_tests.cpp)
    target_link_libraries(owo_lookup_reuse_tests PRIVATE owo_engine)
    target_compile_features(owo_lookup_reuse_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_lookup_reuse_tests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME owo.engine.lookup_reuse COMMAND owo_lookup_reuse_tests)
    add_executable(owo_managed_dictionary_tests tests/engine/managed_dictionary_tests.cpp)
    target_link_libraries(owo_managed_dictionary_tests PRIVATE owo_engine)
    target_compile_features(owo_managed_dictionary_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_managed_dictionary_tests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME owo.engine.managed_dictionary COMMAND owo_managed_dictionary_tests
        "${CMAKE_CURRENT_BINARY_DIR}/managed-dictionary-test-fixture")
    if(WIN32)
        add_executable(owo_candidate_abandonment_contract tests/ipc/candidate_abandonment_contract.cpp)
        target_link_libraries(owo_candidate_abandonment_contract PRIVATE owo_ipc)
        target_compile_features(owo_candidate_abandonment_contract PRIVATE cxx_std_20)
        if(MSVC)
            target_compile_options(owo_candidate_abandonment_contract PRIVATE /W4 /permissive- /utf-8)
        endif()
        add_test(NAME owo.ipc.candidate_abandonment COMMAND owo_candidate_abandonment_contract)
        set_tests_properties(owo.ipc.candidate_abandonment PROPERTIES TIMEOUT 10)
    endif()
    add_executable(owo_local_correction_tests tests/engine/local_correction_tests.cpp)
    target_link_libraries(owo_local_correction_tests PRIVATE owo_engine)
    target_compile_features(owo_local_correction_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_local_correction_tests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME owo.engine.local_corrections COMMAND owo_local_correction_tests)
    add_executable(owo_local_correction_matrix_tests tests/engine/local_correction_matrix_tests.cpp)
    target_link_libraries(owo_local_correction_matrix_tests PRIVATE owo_engine)
    target_compile_features(owo_local_correction_matrix_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_local_correction_matrix_tests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME owo.engine.local_correction_matrix COMMAND owo_local_correction_matrix_tests)
    set_tests_properties(owo.engine.local_correction_matrix PROPERTIES TIMEOUT 60)

    add_executable(owo_user_lexicon_alignment_tests tests/engine/user_lexicon_alignment_tests.cpp)
    target_link_libraries(owo_user_lexicon_alignment_tests PRIVATE owo_engine)
    target_compile_features(owo_user_lexicon_alignment_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_user_lexicon_alignment_tests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME owo.engine.user_lexicon_alignment COMMAND owo_user_lexicon_alignment_tests)

    add_executable(owo_candidate_scheduler_tests
        tests/engine/candidate_scheduler_tests.cpp)
    target_link_libraries(owo_candidate_scheduler_tests PRIVATE owo_engine)
    target_compile_features(owo_candidate_scheduler_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_candidate_scheduler_tests PRIVATE /W4 /permissive- /utf-8)
    else()
        target_compile_options(owo_candidate_scheduler_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME owo.engine.candidate_scheduler COMMAND owo_candidate_scheduler_tests)

    add_executable(owo_contextual_candidate_order_tests
        tests/ipc/contextual_candidate_order_tests.cpp)
    target_include_directories(owo_contextual_candidate_order_tests PRIVATE include)
    target_compile_features(owo_contextual_candidate_order_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_contextual_candidate_order_tests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME owo.ipc.contextual_candidate_order
             COMMAND owo_contextual_candidate_order_tests)

    if(WIN32)
        add_executable(owo_language_context_tests tests/tsf/language_context_tests.cpp)
        target_include_directories(owo_language_context_tests PRIVATE include)
        target_compile_features(owo_language_context_tests PRIVATE cxx_std_20)
        target_compile_options(owo_language_context_tests PRIVATE /W4 /permissive- /utf-8)
        add_test(NAME owo.tsf.language_context COMMAND owo_language_context_tests)
        add_executable(owo_expanded_candidate_pages_tests tests/tsf/expanded_candidate_pages_tests.cpp)
        target_include_directories(owo_expanded_candidate_pages_tests PRIVATE include)
        target_compile_features(owo_expanded_candidate_pages_tests PRIVATE cxx_std_20)
        target_compile_options(owo_expanded_candidate_pages_tests PRIVATE /W4 /permissive- /utf-8)
        add_test(NAME owo.tsf.expanded_candidate_pages COMMAND owo_expanded_candidate_pages_tests)
        add_executable(owo_candidate_backdrop_tests tests/tsf/candidate_backdrop_tests.cpp)
        target_include_directories(owo_candidate_backdrop_tests PRIVATE include)
        target_compile_features(owo_candidate_backdrop_tests PRIVATE cxx_std_20)
        target_compile_options(owo_candidate_backdrop_tests PRIVATE /W4 /permissive- /utf-8)
        add_test(NAME owo.tsf.candidate_backdrop COMMAND owo_candidate_backdrop_tests)
        add_executable(owo_expanded_candidate_service_tests
            tests/tsf/expanded_candidate_service_tests.cpp src/tsf/text_service.cpp src/tsf/selection_assistant.cpp
            src/tsf/pinyin_cursor.cpp src/tsf/input_method_context.cpp)
        target_include_directories(owo_expanded_candidate_service_tests PRIVATE include src/tsf)
        target_compile_features(owo_expanded_candidate_service_tests PRIVATE cxx_std_20)
        target_compile_definitions(owo_expanded_candidate_service_tests PRIVATE OWO_TSF_TEST_ACCESS WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
        target_link_libraries(owo_expanded_candidate_service_tests PRIVATE owo_ipc owo_plugin owo_agent
            ole32 oleaut32 advapi32 uuid user32 gdi32 d2d1 dwrite dwmapi)
        target_compile_options(owo_expanded_candidate_service_tests PRIVATE /W4 /permissive- /utf-8)
        add_test(NAME owo.tsf.expanded_candidate_service COMMAND owo_expanded_candidate_service_tests)
        add_executable(owo_expanded_page_shortcuts_tests tests/config/expanded_page_shortcuts_tests.cpp)
        target_link_libraries(owo_expanded_page_shortcuts_tests PRIVATE owo_config)
        target_compile_features(owo_expanded_page_shortcuts_tests PRIVATE cxx_std_20)
        target_compile_options(owo_expanded_page_shortcuts_tests PRIVATE /W4 /permissive- /utf-8)
        add_test(NAME owo.config.expanded_page_shortcuts COMMAND owo_expanded_page_shortcuts_tests)
        add_executable(owo_composition_learning_tests tests/tsf/composition_learning_tests.cpp)
        target_include_directories(owo_composition_learning_tests PRIVATE include)
        target_link_libraries(owo_composition_learning_tests PRIVATE owo_engine)
        target_compile_features(owo_composition_learning_tests PRIVATE cxx_std_20)
        target_compile_options(owo_composition_learning_tests PRIVATE /W4 /permissive- /utf-8)
        add_test(NAME owo.tsf.composition_learning COMMAND owo_composition_learning_tests)
        add_executable(owo_learning_anchor_tests tests/tsf/learning_anchor_tests.cpp)
        target_include_directories(owo_learning_anchor_tests PRIVATE include)
        target_compile_features(owo_learning_anchor_tests PRIVATE cxx_std_20)
        target_compile_definitions(owo_learning_anchor_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        target_compile_options(owo_learning_anchor_tests PRIVATE /W4 /permissive- /utf-8)
        add_test(NAME owo.tsf.learning_anchor COMMAND owo_learning_anchor_tests)
    endif()

    add_executable(owo_binary_lexicon_tests tests/engine/binary_lexicon_tests.cpp)
    target_link_libraries(owo_binary_lexicon_tests PRIVATE owo_engine)
    target_compile_features(owo_binary_lexicon_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_binary_lexicon_tests PRIVATE /W4 /permissive- /utf-8)
    else()
        target_compile_options(owo_binary_lexicon_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME owo.engine.binary_lexicon COMMAND owo_binary_lexicon_tests)

    add_executable(owo_user_frequency_tests tests/engine/user_frequency_tests.cpp)
    target_link_libraries(owo_user_frequency_tests PRIVATE owo_engine)
    target_compile_features(owo_user_frequency_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_user_frequency_tests PRIVATE /W4 /permissive- /utf-8)
    else()
        target_compile_options(owo_user_frequency_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME owo.engine.user_frequency COMMAND owo_user_frequency_tests)
    add_executable(owo_user_word_retention_tests tests/engine/user_word_retention_tests.cpp)
    target_link_libraries(owo_user_word_retention_tests PRIVATE owo_engine)
    target_compile_features(owo_user_word_retention_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_user_word_retention_tests PRIVATE /W4 /permissive- /utf-8)
    endif()
    add_test(NAME owo.engine.user_word_retention COMMAND owo_user_word_retention_tests)

    add_test(NAME owo.lexicon.compiler
             COMMAND owo_lexicon_compiler
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/lexicon_fixture.tsv
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/lexicon_fixture.manifest
                     ${CMAKE_CURRENT_BINARY_DIR}/lexicon_fixture.owolx)
    add_test(NAME owo.lexicon.compiler_rime_yaml
             COMMAND owo_lexicon_compiler
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/rime_lexicon_fixture.dict.yaml
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/rime_lexicon_fixture.manifest
                     ${CMAKE_CURRENT_BINARY_DIR}/rime_lexicon_fixture.owolx)
    add_test(NAME owo.lexicon.compiler_rime_auto
             COMMAND owo_lexicon_compiler
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/rime_auto_fixture.dict.yaml
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/rime_auto_fixture.manifest
                     ${CMAKE_CURRENT_BINARY_DIR}/rime_auto_fixture.owolx
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/rime_pronunciation_fixture.dict.yaml)
    set_tests_properties(owo.lexicon.compiler_rime_auto PROPERTIES FIXTURES_SETUP rime_auto_fixture)
    add_executable(owo_auto_lexicon_check tests/engine/auto_lexicon_check.cpp)
    target_link_libraries(owo_auto_lexicon_check PRIVATE owo_engine)
    target_compile_features(owo_auto_lexicon_check PRIVATE cxx_std_20)
    add_test(NAME owo.lexicon.compiler_rime_auto_result
             COMMAND owo_auto_lexicon_check ${CMAKE_CURRENT_BINARY_DIR}/rime_auto_fixture.owolx)
    set_tests_properties(owo.lexicon.compiler_rime_auto_result PROPERTIES FIXTURES_REQUIRED rime_auto_fixture)
    add_test(NAME owo.lexicon.compiler_rejects_manifest
             COMMAND owo_lexicon_compiler
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/lexicon_fixture.tsv
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/lexicon_invalid.manifest
                     ${CMAKE_CURRENT_BINARY_DIR}/lexicon_invalid.owolx)
    set_tests_properties(owo.lexicon.compiler_rejects_manifest PROPERTIES WILL_FAIL TRUE)
    add_test(NAME owo.lexicon.compiler_rejects_hash
             COMMAND owo_lexicon_compiler
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/lexicon_fixture.tsv
                     ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/lexicon_wrong_hash.manifest
                     ${CMAKE_CURRENT_BINARY_DIR}/lexicon_wrong_hash.owolx)
    set_tests_properties(owo.lexicon.compiler_rejects_hash PROPERTIES WILL_FAIL TRUE)

    add_executable(owo_protocol_tests tests/protocol/envelope_tests.cpp)
    target_link_libraries(owo_protocol_tests PRIVATE owo_protocol)
    target_compile_features(owo_protocol_tests PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(owo_protocol_tests PRIVATE /W4 /permissive- /utf-8)
    else()
        target_compile_options(owo_protocol_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME owo.protocol.envelope COMMAND owo_protocol_tests)

    if(WIN32)
        if(OWO_ENABLE_ONNXRUNTIME)
            add_executable(owo_onnxruntime_session_tests tests/model/onnxruntime_session_tests.cpp)
            target_link_libraries(owo_onnxruntime_session_tests PRIVATE owo_model_onnxruntime)
            target_compile_features(owo_onnxruntime_session_tests PRIVATE cxx_std_20)
            if(MSVC)
                target_compile_options(owo_onnxruntime_session_tests PRIVATE /W4 /permissive- /utf-8)
            endif()
            add_custom_command(TARGET owo_onnxruntime_session_tests POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        $<TARGET_FILE:owo_onnxruntime_runtime>
                        $<TARGET_FILE_DIR:owo_onnxruntime_session_tests>)
            add_test(NAME owo.model.onnxruntime
                     COMMAND owo_onnxruntime_session_tests
                             ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/model_fixture.manifest)
            add_test(NAME owo.model.onnxruntime_release_layout
                COMMAND powershell -NoProfile -ExecutionPolicy Bypass -File
                        ${CMAKE_CURRENT_SOURCE_DIR}/tests/model/verify_onnxruntime_layout.ps1
                        -HostPath $<TARGET_FILE:owo_model_host>
                        -SdkRoot ${OWO_ONNXRUNTIME_ROOT})
        endif()
        add_test(NAME owo.model.host_rejects_bad_assets
                 COMMAND owo_model_host --asset-manifest
                         ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/model_wrong_hash.manifest)
        set_tests_properties(owo.model.host_rejects_bad_assets PROPERTIES WILL_FAIL TRUE)
        add_executable(owo_messages_tests tests/protocol/messages_tests.cpp)
        add_executable(owo_runtime_launcher_handles_tests tests/settings_center/runtime_launcher_handles_tests.cpp)
        target_compile_features(owo_runtime_launcher_handles_tests PRIVATE cxx_std_20)
        target_compile_definitions(owo_runtime_launcher_handles_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
        if(MSVC)
            target_compile_options(owo_runtime_launcher_handles_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
        endif()
        add_test(NAME owo.runtime.launcher_handles COMMAND owo_runtime_launcher_handles_tests)
        target_link_libraries(owo_messages_tests PRIVATE owo_protocol)
        target_compile_features(owo_messages_tests PRIVATE cxx_std_20)
        if(MSVC)
            target_compile_options(owo_messages_tests PRIVATE /W4 /permissive- /utf-8)
        endif()
        add_test(NAME owo.protocol.messages COMMAND owo_messages_tests)

        add_executable(owo_tsf_smoke tests/tsf/dll_smoke.cpp)
        target_compile_features(owo_tsf_smoke PRIVATE cxx_std_20)
        target_compile_definitions(owo_tsf_smoke PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        target_link_libraries(owo_tsf_smoke PRIVATE ole32 uuid)
        if(MSVC)
            target_compile_options(owo_tsf_smoke PRIVATE /W4 /permissive- /utf-8)
        endif()
        add_test(NAME owo.tsf.dll_smoke
                 COMMAND owo_tsf_smoke $<TARGET_FILE:owo_tsf>)

        add_executable(owo_input_method_context_tests tests/tsf/input_method_context_tests.cpp src/tsf/input_method_context.cpp)
        target_include_directories(owo_input_method_context_tests PRIVATE include)
        target_compile_features(owo_input_method_context_tests PRIVATE cxx_std_20)
        target_compile_definitions(owo_input_method_context_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        target_compile_options(owo_input_method_context_tests PRIVATE /W4 /permissive- /utf-8)
        target_link_libraries(owo_input_method_context_tests PRIVATE ole32 oleaut32 uuid)
        add_test(NAME owo.tsf.input_method_context COMMAND owo_input_method_context_tests)

        add_executable(owo_candidate_window_order_tests tests/tsf/candidate_window_order_tests.cpp)
        target_include_directories(owo_candidate_window_order_tests PRIVATE include)
        target_compile_features(owo_candidate_window_order_tests PRIVATE cxx_std_20)
        target_compile_definitions(owo_candidate_window_order_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        target_link_libraries(owo_candidate_window_order_tests PRIVATE user32)
        if(MSVC)
            target_compile_options(owo_candidate_window_order_tests PRIVATE /W4 /permissive- /utf-8)
        endif()
        add_test(NAME owo.tsf.candidate_window_order COMMAND owo_candidate_window_order_tests)
        add_executable(owo_pinyin_cursor_tests
            tests/tsf/pinyin_cursor_tests.cpp
            src/tsf/pinyin_cursor.cpp)
        target_include_directories(owo_pinyin_cursor_tests PRIVATE include)
        target_compile_features(owo_pinyin_cursor_tests PRIVATE cxx_std_20)
        if(MSVC)
            target_compile_options(owo_pinyin_cursor_tests PRIVATE /W4 /permissive- /utf-8)
        endif()
        add_test(NAME owo.tsf.pinyin_cursor COMMAND owo_pinyin_cursor_tests)

        add_executable(owo_unicode_palette_scroll_tests tests/tsf/unicode_palette_scroll_tests.cpp)
        target_include_directories(owo_unicode_palette_scroll_tests PRIVATE include)
        target_compile_features(owo_unicode_palette_scroll_tests PRIVATE cxx_std_20)
        add_test(NAME owo.tsf.unicode_palette_scroll COMMAND owo_unicode_palette_scroll_tests)

        add_executable(owo_ipc_integration tests/ipc/core_service_integration.cpp)
        target_link_libraries(owo_ipc_integration PRIVATE owo_ipc)
        target_compile_features(owo_ipc_integration PRIVATE cxx_std_20)
        target_compile_definitions(owo_ipc_integration PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        if(MSVC)
            target_compile_options(owo_ipc_integration PRIVATE /W4 /permissive- /utf-8)
        endif()
        add_executable(owo_named_pipe_reconnect_tests tests/ipc/named_pipe_reconnect_tests.cpp)
        target_link_libraries(owo_named_pipe_reconnect_tests PRIVATE owo_ipc)
        target_compile_features(owo_named_pipe_reconnect_tests PRIVATE cxx_std_20)
        target_compile_definitions(owo_named_pipe_reconnect_tests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        if(MSVC)
            target_compile_options(owo_named_pipe_reconnect_tests PRIVATE /W4 /permissive- /utf-8)
        endif()
        add_test(NAME owo.ipc.named_pipe_reconnect COMMAND owo_named_pipe_reconnect_tests)
        set_tests_properties(owo.ipc.named_pipe_reconnect PROPERTIES TIMEOUT 5)
        add_executable(owo_core_service_contract tests/ipc/core_service_contract.cpp)
        add_executable(owo_candidate_timing_contract tests/ipc/candidate_timing_contract.cpp)
        add_executable(owo_model_wait_cancellation_contract tests/ipc/model_wait_cancellation_contract.cpp)
        target_link_libraries(owo_model_wait_cancellation_contract PRIVATE owo_ipc)
        target_compile_features(owo_model_wait_cancellation_contract PRIVATE cxx_std_20)
        target_compile_definitions(owo_model_wait_cancellation_contract PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        if(MSVC)
            target_compile_options(owo_model_wait_cancellation_contract PRIVATE /W4 /permissive- /utf-8)
        endif()
        add_test(NAME owo.ipc.model_wait_cancellation COMMAND owo_model_wait_cancellation_contract
            "${CMAKE_CURRENT_BINARY_DIR}/model-wait-cancellation")
        set_tests_properties(owo.ipc.model_wait_cancellation PROPERTIES TIMEOUT 15)
        target_link_libraries(owo_candidate_timing_contract PRIVATE owo_ipc)
        target_compile_features(owo_candidate_timing_contract PRIVATE cxx_std_20)
        target_compile_definitions(owo_candidate_timing_contract PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        if(MSVC)
            target_compile_options(owo_candidate_timing_contract PRIVATE /W4 /permissive- /utf-8)
        endif()
        add_test(NAME owo.ipc.candidate_timing_contract COMMAND owo_candidate_timing_contract
            "${CMAKE_CURRENT_BINARY_DIR}/candidate-timing-contract")
        set_tests_properties(owo.ipc.candidate_timing_contract PROPERTIES TIMEOUT 15)
        target_link_libraries(owo_core_service_contract PRIVATE owo_ipc)
        target_compile_features(owo_core_service_contract PRIVATE cxx_std_20)
        target_compile_definitions(owo_core_service_contract PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        if(MSVC)
            target_compile_options(owo_core_service_contract PRIVATE /W4 /permissive- /utf-8)
        endif()
        add_test(NAME owo.ipc.core_service_contract COMMAND owo_core_service_contract)
        set_tests_properties(owo.ipc.core_service_contract PROPERTIES TIMEOUT 15)
        add_executable(owo_local_correction_contract tests/ipc/local_correction_contract.cpp)
        target_link_libraries(owo_local_correction_contract PRIVATE owo_ipc)
        target_compile_features(owo_local_correction_contract PRIVATE cxx_std_20)
        if(MSVC)
            target_compile_options(owo_local_correction_contract PRIVATE /W4 /permissive- /utf-8 /EHsc)
        endif()
        add_test(NAME owo.ipc.local_correction_contract COMMAND owo_local_correction_contract)
        set_tests_properties(owo.ipc.local_correction_contract PROPERTIES TIMEOUT 20)
        add_executable(owo_joint_partition_contract tests/ipc/joint_partition_contract.cpp)
        add_executable(owo_candidate_snapshot_contract tests/ipc/candidate_snapshot_contract.cpp)
        target_link_libraries(owo_candidate_snapshot_contract PRIVATE owo_ipc)
        target_compile_features(owo_candidate_snapshot_contract PRIVATE cxx_std_20)
        if(MSVC)
            target_compile_options(owo_candidate_snapshot_contract PRIVATE /W4 /permissive- /utf-8 /EHsc)
        endif()
        add_test(NAME owo.ipc.candidate_snapshot_contract COMMAND owo_candidate_snapshot_contract)
        set_tests_properties(owo.ipc.candidate_snapshot_contract PROPERTIES TIMEOUT 60)

        add_executable(owo_zero_candidate_contract tests/ipc/zero_candidate_contract.cpp)
        target_link_libraries(owo_zero_candidate_contract PRIVATE owo_ipc)
        target_compile_features(owo_zero_candidate_contract PRIVATE cxx_std_20)
        if(MSVC)
            target_compile_options(owo_zero_candidate_contract PRIVATE /W4 /permissive- /utf-8 /EHsc)
        endif()
        add_test(NAME owo.ipc.zero_candidate_contract COMMAND owo_zero_candidate_contract)
        set_tests_properties(owo.ipc.zero_candidate_contract PROPERTIES TIMEOUT 15)
        target_link_libraries(owo_joint_partition_contract PRIVATE owo_ipc)
        target_compile_features(owo_joint_partition_contract PRIVATE cxx_std_20)
        if(MSVC)
            target_compile_options(owo_joint_partition_contract PRIVATE /W4 /permissive- /utf-8 /EHsc)
        endif()
        add_test(NAME owo.ipc.joint_partition_contract COMMAND owo_joint_partition_contract)
        set_tests_properties(owo.ipc.joint_partition_contract PROPERTIES TIMEOUT 20)
        add_executable(owo_core_config_contract tests/ipc/core_config_contract.cpp)
        add_executable(owo_managed_dictionary_contract tests/ipc/managed_dictionary_contract.cpp)
        target_link_libraries(owo_managed_dictionary_contract PRIVATE owo_ipc)
        target_compile_features(owo_managed_dictionary_contract PRIVATE cxx_std_20)
        if(MSVC)
            target_compile_options(owo_managed_dictionary_contract PRIVATE /W4 /permissive- /utf-8 /EHsc)
        endif()
        add_test(NAME owo.ipc.managed_dictionary_contract COMMAND owo_managed_dictionary_contract)
        set_tests_properties(owo.ipc.managed_dictionary_contract PROPERTIES TIMEOUT 30)
        target_link_libraries(owo_core_config_contract PRIVATE owo_ipc)
        target_compile_features(owo_core_config_contract PRIVATE cxx_std_20)
        target_compile_definitions(owo_core_config_contract PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        if(MSVC)
            target_compile_options(owo_core_config_contract PRIVATE /W4 /permissive- /utf-8 /EHsc)
        endif()
        add_test(NAME owo.ipc.core_config_contract COMMAND owo_core_config_contract
                 ${CMAKE_CURRENT_BINARY_DIR}/core-config-contract)
        set_tests_properties(owo.ipc.core_config_contract PROPERTIES TIMEOUT 15)
        add_executable(owo_model_confidence_contract tests/ipc/model_confidence_contract.cpp)
        target_link_libraries(owo_model_confidence_contract PRIVATE owo_ipc)
        target_compile_features(owo_model_confidence_contract PRIVATE cxx_std_20)
        target_compile_definitions(owo_model_confidence_contract PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        if(MSVC)
            target_compile_options(owo_model_confidence_contract PRIVATE /W4 /permissive- /utf-8 /EHsc)
        endif()
        add_test(NAME owo.ipc.model_confidence_contract COMMAND owo_model_confidence_contract)
        set_tests_properties(owo.ipc.model_confidence_contract PROPERTIES TIMEOUT 20)
        add_executable(owo_singleton_decay_contract tests/ipc/singleton_decay_contract.cpp)
        target_link_libraries(owo_singleton_decay_contract PRIVATE owo_ipc)
        target_compile_features(owo_singleton_decay_contract PRIVATE cxx_std_20)
        target_compile_definitions(owo_singleton_decay_contract PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        if(MSVC)
            target_compile_options(owo_singleton_decay_contract PRIVATE /W4 /permissive- /utf-8 /EHsc)
        endif()
        add_test(NAME owo.ipc.singleton_decay_contract COMMAND owo_singleton_decay_contract)
        set_tests_properties(owo.ipc.singleton_decay_contract PROPERTIES TIMEOUT 20)
        add_executable(owo_user_learning_contract tests/ipc/user_learning_contract.cpp)
        target_link_libraries(owo_user_learning_contract PRIVATE owo_ipc)
        target_compile_features(owo_user_learning_contract PRIVATE cxx_std_20)
        target_compile_options(owo_user_learning_contract PRIVATE /W4 /permissive- /utf-8 /EHsc)
        add_test(NAME owo.ipc.user_learning_contract COMMAND owo_user_learning_contract)
        set_tests_properties(owo.ipc.user_learning_contract PROPERTIES TIMEOUT 20)
        add_executable(owo_user_lexicon_management_tests tests/ipc/user_lexicon_management_tests.cpp)
        target_link_libraries(owo_user_lexicon_management_tests PRIVATE owo_ipc)
        target_compile_features(owo_user_lexicon_management_tests PRIVATE cxx_std_20)
        if(MSVC)
            target_compile_options(owo_user_lexicon_management_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
        endif()
        add_test(NAME owo.ipc.user_lexicon_management COMMAND owo_user_lexicon_management_tests)
        set_tests_properties(owo.ipc.user_lexicon_management PROPERTIES TIMEOUT 20)
    endif()
endif()

# Independent Wubi86 Phase 1 library: deliberately not linked into the pinyin/runtime targets.
add_library(owo_wubi86 STATIC
    src/wubi86/wubi86_types.cpp
    src/wubi86/wubi86_code_table.cpp
    src/wubi86/wubi86_encoder.cpp
    src/wubi86/wubi86_dictionary.cpp
    src/wubi86/wubi86_trie.cpp)
target_include_directories(owo_wubi86 PUBLIC include)
target_compile_features(owo_wubi86 PUBLIC cxx_std_20)
if(MSVC)
    target_compile_options(owo_wubi86 PRIVATE /W4 /permissive- /utf-8 /EHsc)
else()
    target_compile_options(owo_wubi86 PRIVATE -Wall -Wextra -Wpedantic)
endif()
if(BUILD_TESTING)
    add_executable(owo_wubi86_tests tests/wubi86/wubi86_tests.cpp)
    target_link_libraries(owo_wubi86_tests PRIVATE owo_wubi86)
    if(MSVC)
        target_compile_options(owo_wubi86_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    else()
        target_compile_options(owo_wubi86_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME owo.wubi86.phase1 COMMAND owo_wubi86_tests
        ${CMAKE_CURRENT_SOURCE_DIR}/data/wubi86/main.tsv)
endif()

if(BUILD_TESTING)
    add_executable(owo_wubi86_coverage_tests tests/wubi86/wubi86_coverage_tests.cpp)
    target_link_libraries(owo_wubi86_coverage_tests PRIVATE owo_wubi86)
    if(MSVC)
        target_compile_options(owo_wubi86_coverage_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    else()
        target_compile_options(owo_wubi86_coverage_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME owo.wubi86.coverage COMMAND owo_wubi86_coverage_tests
        ${CMAKE_CURRENT_SOURCE_DIR}/data/wubi86/main.tsv)
    set_tests_properties(owo.wubi86.coverage PROPERTIES TIMEOUT 180)
endif()

if(BUILD_TESTING AND Python3_Interpreter_FOUND)
    add_test(NAME owo.wubi86.data_integrity COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/tools/wubi86/verify_data.py)
endif()

if(WIN32)
# English word completion is an opt-in process plugin, not a built-in language mode.
    add_library(owo_english_provider STATIC plugins/english/src/provider.cpp)
    target_link_libraries(owo_english_provider PUBLIC owo_engine bcrypt)
    target_compile_options(owo_english_provider PRIVATE /W4 /permissive- /utf-8 /EHsc)
    add_executable(owo_english_plugin plugins/english/src/main.cpp)
    target_link_libraries(owo_english_plugin PRIVATE owo_english_provider owo_plugin_contract owo_input_method_protocol advapi32)
    target_compile_options(owo_english_plugin PRIVATE /W4 /permissive- /utf-8 /EHsc)
    set(OWO_ENGLISH_STAGE "${CMAKE_CURRENT_BINARY_DIR}/english-plugin/$<CONFIG>")
    add_custom_target(owo_english_package
        COMMAND ${CMAKE_COMMAND} -E make_directory "${OWO_ENGLISH_STAGE}/bin"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:owo_english_plugin> "${OWO_ENGLISH_STAGE}/bin/owo_english_plugin.exe"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/plugins/english/manifest.json" "${CMAKE_CURRENT_SOURCE_DIR}/plugins/english/config.schema.json" "${CMAKE_CURRENT_SOURCE_DIR}/plugins/english/README.md" "${OWO_ENGLISH_STAGE}"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/plugins/english/input-schemes" "${OWO_ENGLISH_STAGE}/input-schemes"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/plugins/english/assets" "${OWO_ENGLISH_STAGE}/assets"
        DEPENDS owo_english_plugin VERBATIM)
    if(BUILD_TESTING)
        add_executable(owo_english_tests tests/english/english_tests.cpp)
        target_link_libraries(owo_english_tests PRIVATE owo_english_provider owo_core_plugin owo_ipc)
        target_compile_options(owo_english_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
        add_dependencies(owo_english_tests owo_english_package)
        add_test(NAME owo.english.provider COMMAND owo_english_tests provider "${OWO_ENGLISH_STAGE}" "${CMAKE_CURRENT_BINARY_DIR}/english-test-stores")
        add_test(NAME owo.english.process COMMAND owo_english_tests process "${OWO_ENGLISH_STAGE}" "${CMAKE_CURRENT_BINARY_DIR}/english-test-stores")
        set_tests_properties(owo.english.provider owo.english.process PROPERTIES TIMEOUT 30)
    endif()
endif()

if(WIN32)
# Wubi process adapter reuses the existing engine DTO and PluginHost wire contract.
add_library(owo_wubi86_provider STATIC plugins/wubi86/src/provider.cpp plugins/wubi86/src/learning.cpp)
target_link_libraries(owo_wubi86_provider PUBLIC owo_wubi86 owo_engine bcrypt)
if(MSVC)
    target_compile_options(owo_wubi86_provider PRIVATE /W4 /permissive- /utf-8 /EHsc)
endif()
if(WIN32)
    add_executable(owo_wubi86_plugin plugins/wubi86/src/main.cpp)
    target_link_libraries(owo_wubi86_plugin PRIVATE owo_wubi86_provider owo_plugin_contract owo_input_method_protocol advapi32)
    target_compile_options(owo_wubi86_plugin PRIVATE /W4 /permissive- /utf-8 /EHsc)
endif()
if(BUILD_TESTING)
    add_executable(owo_wubi86_provider_tests tests/wubi86/provider_tests.cpp)
    target_link_libraries(owo_wubi86_provider_tests PRIVATE owo_wubi86_provider)
    if(MSVC)
        target_compile_options(owo_wubi86_provider_tests PRIVATE /utf-8 /EHsc)
    endif()
    add_test(NAME owo.wubi86.provider COMMAND owo_wubi86_provider_tests ${CMAKE_CURRENT_SOURCE_DIR}/data/wubi86/main.tsv)
endif()

endif()

if(WIN32)
    set(OWO_WUBI86_STAGE "${CMAKE_CURRENT_BINARY_DIR}/wubi86-plugin/$<CONFIG>")
    add_custom_target(owo_wubi86_package
        COMMAND ${CMAKE_COMMAND} -E make_directory "${OWO_WUBI86_STAGE}/bin" "${OWO_WUBI86_STAGE}/assets"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:owo_wubi86_plugin> "${OWO_WUBI86_STAGE}/bin/owo_wubi86_plugin.exe"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/plugins/wubi86/manifest.json" "${OWO_WUBI86_STAGE}/manifest.json"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/plugins/wubi86/config.schema.json" "${OWO_WUBI86_STAGE}/config.schema.json"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/plugins/wubi86/input-schemes" "${OWO_WUBI86_STAGE}/input-schemes"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/data/wubi86/main.tsv" "${OWO_WUBI86_STAGE}/assets/main.tsv"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/data/wubi86/LICENSE.upstream" "${OWO_WUBI86_STAGE}/assets/LICENSE.upstream"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/data/wubi86/LICENSE.pywubi" "${OWO_WUBI86_STAGE}/assets/LICENSE.pywubi"
        DEPENDS owo_wubi86_plugin VERBATIM)
endif()

if(WIN32 AND BUILD_TESTING)
    add_executable(owo_wubi86_process_tests tests/wubi86/process_tests.cpp)
    target_link_libraries(owo_wubi86_process_tests PRIVATE owo_wubi86_provider owo_core_plugin owo_ipc)
    target_compile_options(owo_wubi86_process_tests PRIVATE /utf-8 /EHsc)
    add_dependencies(owo_wubi86_process_tests owo_wubi86_package)
    add_test(NAME owo.wubi86.process COMMAND owo_wubi86_process_tests
        ${CMAKE_CURRENT_BINARY_DIR}/wubi86-test-stores ${OWO_WUBI86_STAGE})
    set_tests_properties(owo.wubi86.process PROPERTIES TIMEOUT 90)
endif()

if(WIN32 AND BUILD_TESTING)
    add_executable(owo_wubi86_learning_tests tests/wubi86/learning_tests.cpp)
    target_link_libraries(owo_wubi86_learning_tests PRIVATE owo_wubi86_provider owo_input_method_protocol)
    target_compile_options(owo_wubi86_learning_tests PRIVATE /utf-8 /EHsc)
    add_test(NAME owo.wubi86.learning COMMAND owo_wubi86_learning_tests
        ${CMAKE_CURRENT_SOURCE_DIR}/data/wubi86/main.tsv ${CMAKE_CURRENT_BINARY_DIR}/wubi86-test-stores)
endif()

if(WIN32)
    add_library(owo_tsf_write STATIC src/tsf/scheme_commit.cpp)
    target_include_directories(owo_tsf_write PUBLIC include)
    target_compile_features(owo_tsf_write PUBLIC cxx_std_20)
    target_compile_options(owo_tsf_write PRIVATE /W4 /permissive- /utf-8 /EHsc)
    target_link_libraries(owo_tsf PRIVATE owo_tsf_write)
    if(TARGET owo_expanded_candidate_service_tests)
        target_link_libraries(owo_expanded_candidate_service_tests PRIVATE owo_tsf_write)
    endif()
endif()

if(WIN32 AND BUILD_TESTING)
    add_executable(owo_tsf_scheme_commit_tests tests/tsf/scheme_commit_session_tests.cpp)
    target_compile_options(owo_tsf_scheme_commit_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    target_compile_definitions(owo_tsf_scheme_commit_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(owo_tsf_scheme_commit_tests PRIVATE owo_tsf_write ole32 uuid user32)
    add_test(NAME owo.tsf.scheme_commit_session COMMAND owo_tsf_scheme_commit_tests)
endif()

if(WIN32 AND BUILD_TESTING)
    add_executable(owo_wubi_commit_service_tests tests/tsf/wubi_commit_service_tests.cpp
        src/tsf/text_service.cpp src/tsf/selection_assistant.cpp src/tsf/pinyin_cursor.cpp src/tsf/input_method_context.cpp)
    target_include_directories(owo_wubi_commit_service_tests PRIVATE include src/tsf)
    target_compile_features(owo_wubi_commit_service_tests PRIVATE cxx_std_20)
    target_compile_definitions(owo_wubi_commit_service_tests PRIVATE OWO_TSF_TEST_ACCESS WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
    target_compile_options(owo_wubi_commit_service_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    target_link_libraries(owo_wubi_commit_service_tests PRIVATE owo_tsf_write owo_wubi86_provider owo_core_plugin owo_ipc owo_plugin owo_agent ole32 oleaut32 advapi32 uuid user32 gdi32 d2d1 dwrite dwmapi)
    add_dependencies(owo_wubi_commit_service_tests owo_wubi86_package)
    add_test(NAME owo.tsf.wubi_commit_service COMMAND owo_wubi_commit_service_tests
        ${CMAKE_CURRENT_BINARY_DIR}/wubi86-test-stores ${OWO_WUBI86_STAGE})
    set_tests_properties(owo.tsf.wubi_commit_service PROPERTIES TIMEOUT 90)
endif()

if(WIN32 AND BUILD_TESTING)
    add_executable(owo_selection_assistant_tests tests/tsf/selection_assistant_tests.cpp
        src/tsf/text_service.cpp src/tsf/selection_assistant.cpp src/tsf/pinyin_cursor.cpp src/tsf/input_method_context.cpp)
    target_include_directories(owo_selection_assistant_tests PRIVATE include src/tsf tests/tsf)
    target_compile_features(owo_selection_assistant_tests PRIVATE cxx_std_20)
    target_compile_definitions(owo_selection_assistant_tests PRIVATE OWO_TSF_TEST_ACCESS WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
    target_compile_options(owo_selection_assistant_tests PRIVATE /W4 /permissive- /utf-8 /EHsc)
    target_link_libraries(owo_selection_assistant_tests PRIVATE owo_tsf_write owo_ipc owo_plugin owo_agent ole32 oleaut32 advapi32 uuid user32 gdi32 d2d1 dwrite dwmapi)
    add_test(NAME owo.tsf.selection_assistant COMMAND owo_selection_assistant_tests)
    add_test(NAME owo.tsf.selection_assistant_packaged_layout
        COMMAND owo_selection_assistant_tests --package-layout)
    set_tests_properties(owo.tsf.selection_assistant PROPERTIES TIMEOUT 30)
endif()
