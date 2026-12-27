cmake_minimum_required(VERSION 3.16)
project(pi_cpp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 目录规范：头文件一律放 include/pi/<层>/，src 只放实现（防止头文件回流到 src）
file(GLOB_RECURSE PI_STRAY_HEADERS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.h" "${CMAKE_CURRENT_SOURCE_DIR}/src/*.hpp")
if(PI_STRAY_HEADERS)
  message(FATAL_ERROR "src/ 下不应有头文件，请移到 include/pi/：${PI_STRAY_HEADERS}")
endif()

option(PI_WARNINGS_AS_ERRORS "Treat project warnings as errors" OFF)
set(PI_SANITIZER "" CACHE STRING "Sanitizer: address or thread")
set_property(CACHE PI_SANITIZER PROPERTY STRINGS "" address thread)
add_library(pi_build_options INTERFACE)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(pi_build_options INTERFACE -Wall -Wextra -Wpedantic)
  if(PI_WARNINGS_AS_ERRORS)
    target_compile_options(pi_build_options INTERFACE -Werror)
  endif()
  if(PI_SANITIZER STREQUAL "address")
    target_compile_options(pi_build_options INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(pi_build_options INTERFACE -fsanitize=address,undefined)
  elseif(PI_SANITIZER STREQUAL "thread")
    target_compile_options(pi_build_options INTERFACE -fsanitize=thread -fno-omit-frame-pointer)
    target_link_options(pi_build_options INTERFACE -fsanitize=thread)
  elseif(NOT PI_SANITIZER STREQUAL "")
    message(FATAL_ERROR "Unsupported PI_SANITIZER: ${PI_SANITIZER}")
  endif()
endif()

option(BUILD_TESTING "Build google test" ON)
# 导出 compile_commands.json，供 IDE（VS Code C/C++ 扩展）跟随真实编译配置
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(FetchContent)

# 每个构建目录使用独立依赖树，避免 Make/Ninja 或不同平台共享 CMake 产物。
set(FETCHCONTENT_BASE_DIR "${CMAKE_BINARY_DIR}/_deps")

# JSON and stb are vendored header libraries. Only tests need FetchContent.
if(BUILD_TESTING)
  # 声明 googletest（单元测试框架）
  FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.14.0
    GIT_SHALLOW    TRUE
    GIT_PROGRESS   TRUE
  )
endif()
# HTTP/1.1 使用 POSIX socket，OpenSSL 负责 TLS，zlib 可选。
find_package(OpenSSL 1.1.1 REQUIRED)
find_package(ZLIB QUIET)
find_package(Threads REQUIRED)

# 下载并配置测试依赖
if(BUILD_TESTING)
  FetchContent_MakeAvailable(googletest)
endif()

# ============ pi_net：POSIX socket 与 HTTP 客户端 ============
add_library(pi_net STATIC
  src/net/socket.cpp
  src/net/http_client.cpp
)
target_include_directories(pi_net PUBLIC include)
target_link_libraries(pi_net PRIVATE Threads::Threads OpenSSL::SSL OpenSSL::Crypto pi_build_options)
if(ZLIB_FOUND)
  target_link_libraries(pi_net PRIVATE ZLIB::ZLIB)
  target_compile_definitions(pi_net PRIVATE PI_HAVE_ZLIB=1)
endif()

# ============ pi_core：ai + agent + harness ============
add_library(pi_core STATIC
  src/ai/sse_parser.cpp
  src/ai/json_util.cpp
  src/ai/model_registry.cpp
  src/ai/openai_mini.cpp
  src/ai/openai_request.cpp
  src/ai/openai_transport.cpp
  src/agent/agent_loop.cpp
  src/agent/tool_executor.cpp
  src/agent/agent.cpp
  src/agent/json_schema.cpp
  src/agent/subagent_tool.cpp
  src/harness/env.cpp
  src/harness/posix_shell.cpp
  src/harness/uuid.cpp
  src/harness/session.cpp
  src/harness/session_codec.cpp
  src/harness/jsonl_repo.cpp
  src/harness/compaction.cpp
  src/harness/compaction_summary.cpp
  src/harness/skills.cpp
  src/harness/prompt_templates.cpp
  src/harness/agent_harness.cpp
  src/harness/system_prompt.cpp
)

target_include_directories(pi_core PUBLIC include)
target_link_libraries(pi_core PUBLIC pi_net Threads::Threads PRIVATE pi_build_options)
# vendored nlohmann/json（见 third_party/nlohmann_json/README.md）
target_include_directories(pi_core SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nlohmann_json)

# ============ pi_tools：内置编码工具 ============
add_library(pi_tools STATIC
  src/tools/coding_tools.cpp
  src/tools/workspace.cpp
  src/tools/file_tools.cpp
  src/tools/bash_tool.cpp
  src/tools/web_tools.cpp
)
target_link_libraries(pi_tools PUBLIC pi_core PRIVATE pi_build_options)

# ============ pi_app：会话、配置与终端界面 ============
add_library(pi_app STATIC
  src/app/settings.cpp
  src/app/images.cpp
  src/app/memory_monitor.cpp
  src/app/repl.cpp
  src/app/repl_events.cpp
  src/app/repl_render.cpp
  src/app/repl_commands.cpp
  src/app/conversation_format.cpp
  src/app/terminal_input.cpp
  src/app/agent_session.cpp
)
target_link_libraries(pi_app PUBLIC pi_core pi_tools PRIVATE pi_build_options)
target_include_directories(pi_app SYSTEM PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb)

add_executable(picpp apps/repl/main.cpp)
target_link_libraries(picpp PRIVATE pi_app pi_build_options)

if(BUILD_TESTING)
  # ============ pi_tests：单元测试 ============
  add_executable(pi_tests
    tests/ai/json_util_test.cpp
    tests/ai/sse_parser_test.cpp
    tests/ai/model_registry_test.cpp
    tests/ai/transport_test.cpp
    tests/ai/openai_mini_test.cpp
    tests/net/http_client_test.cpp
    tests/agent/pending_queue_test.cpp
    tests/agent/agent_loop_test.cpp
    tests/agent/tool_executor_test.cpp
    tests/agent/json_schema_test.cpp
    tests/agent/subagent_tool_test.cpp
    tests/harness/session_test.cpp
    tests/harness/session_codec_test.cpp
    tests/harness/posix_shell_test.cpp
    tests/harness/agent_harness_test.cpp
    tests/harness/compaction_test.cpp
    tests/harness/skills_test.cpp
    tests/harness/templates_test.cpp
    tests/tools/coding_tools_test.cpp
    tests/tools/web_tools_test.cpp
    tests/app/settings_test.cpp
    tests/app/memory_monitor_test.cpp
    tests/app/usage_format_test.cpp
    tests/app/selection_test.cpp
    tests/app/theme_test.cpp
    tests/app/conversation_format_test.cpp
    tests/app/repl_events_test.cpp
    tests/app/agent_session_test.cpp
  )
  target_include_directories(pi_tests PRIVATE tests)
  if(ZLIB_FOUND)
    target_compile_definitions(pi_tests PRIVATE PI_HAVE_ZLIB=1)
  endif()
  target_link_libraries(pi_tests PRIVATE pi_app gtest_main pi_build_options)

  enable_testing()
  add_test(NAME pi_tests COMMAND pi_tests)
  set_tests_properties(pi_tests PROPERTIES TIMEOUT 120)

  find_package(Python3 3.8 QUIET COMPONENTS Interpreter)
  if(UNIX AND Python3_Interpreter_FOUND)
    add_test(NAME pi_repl_test COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/app/repl_test.py" $<TARGET_FILE:picpp>)
    set_tests_properties(pi_repl_test PROPERTIES TIMEOUT 40)
  endif()

  # 仅测试时用命令行工具生成一次性证书，验证真实客户端的 TLS 校验。
  find_program(PI_OPENSSL_CLI openssl HINTS "$ENV{OPENSSL_ROOT_DIR}/bin")
  if(Python3_Interpreter_FOUND AND PI_OPENSSL_CLI)
    add_test(NAME pi_tls_test COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/net/tls_test.py" $<TARGET_FILE:picpp> "${PI_OPENSSL_CLI}")
    set_tests_properties(pi_tls_test PROPERTIES TIMEOUT 50)
  endif()
endif()
