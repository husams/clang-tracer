include(FetchContent)

function(tracer_add_native_repl)
  if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
  endif()
  # No linkage to tracer_compat/context targets: they propagate C++20. This
  # portable client and its private generated RPC bindings must remain C++17.
  set(CMAKE_CXX_STANDARD 17)
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
  set(CMAKE_CXX_EXTENSIONS OFF)
  set(BUILD_SHARED_LIBS OFF)
  # ANTLR otherwise FORCE-writes a default build type into the parent cache.
  if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
  endif()
  set(REPLXX_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(REPLXX_BUILD_PACKAGE OFF CACHE BOOL "" FORCE)
  set(ANTLR_BUILD_CPP_TESTS OFF CACHE BOOL "" FORCE)
  set(ANTLR_BUILD_SHARED OFF CACHE BOOL "" FORCE)
  set(ANTLR_BUILD_STATIC ON CACHE BOOL "" FORCE)
  set(ANTLR4_INSTALL OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(tracer_replxx
    URL https://codeload.github.com/AmokHuginnsson/replxx/tar.gz/refs/tags/release-0.0.4
    URL_HASH SHA256=a22988b2184e1d256e2d111b5749e16ffb1accbf757c7b248226d73c426844c4)
  FetchContent_Declare(tracer_antlr
    URL https://www.antlr.org/download/antlr4-cpp-runtime-4.13.2-source.zip
    URL_HASH SHA256=0ed13668906e86dbc0dcddf30fdee68c10203dea4e83852b4edb810821bee3c4)
  FetchContent_MakeAvailable(tracer_replxx tracer_antlr)
  set(_repl "${CMAKE_CURRENT_SOURCE_DIR}/src/repl")
  add_library(tracer_repl_commands STATIC
    "${_repl}/commands.cpp"
    "${_repl}/generated/TracerCommandsLexer.cpp"
    "${_repl}/generated/TracerCommandsParser.cpp"
    "${_repl}/generated/TracerCommandsVisitor.cpp"
    "${_repl}/generated/TracerCommandsBaseVisitor.cpp")
  target_include_directories(tracer_repl_commands PUBLIC "${_repl}"
    "${CMAKE_CURRENT_SOURCE_DIR}/include")
  target_include_directories(tracer_repl_commands SYSTEM PRIVATE "${_repl}/generated")
  target_link_libraries(tracer_repl_commands PRIVATE antlr4_static)
  find_package(Threads REQUIRED)
  find_package(Protobuf QUIET CONFIG)
  if(NOT Protobuf_FOUND)
    find_package(Protobuf REQUIRED)
  endif()
  find_package(gRPC REQUIRED CONFIG)
  find_package(SQLite3 REQUIRED)
  set(CMAKE_CXX_STANDARD 17)
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
  set(CMAKE_CXX_EXTENSIONS OFF)
  set(_generated "${CMAKE_CURRENT_BINARY_DIR}/repl-generated")
  file(MAKE_DIRECTORY "${_generated}")
  add_custom_command(
    OUTPUT "${_generated}/tracer.pb.cc" "${_generated}/tracer.pb.h"
           "${_generated}/tracer.grpc.pb.cc" "${_generated}/tracer.grpc.pb.h"
           "${_generated}/context_transport.pb.cc" "${_generated}/context_transport.pb.h"
    COMMAND protobuf::protoc
    ARGS --proto_path=${CMAKE_CURRENT_SOURCE_DIR}/proto
         --cpp_out=${_generated} --grpc_out=${_generated}
         --plugin=protoc-gen-grpc=$<TARGET_FILE:gRPC::grpc_cpp_plugin>
         "${CMAKE_CURRENT_SOURCE_DIR}/proto/tracer.proto"
    COMMAND protobuf::protoc
    ARGS --proto_path=${CMAKE_CURRENT_SOURCE_DIR}/proto --cpp_out=${_generated}
         "${CMAKE_CURRENT_SOURCE_DIR}/proto/context_transport.proto"
    DEPENDS proto/tracer.proto proto/context_transport.proto protobuf::protoc gRPC::grpc_cpp_plugin
    VERBATIM)
  add_library(tracer_repl_rpc STATIC "${_generated}/tracer.pb.cc"
    "${_generated}/tracer.grpc.pb.cc" "${_generated}/context_transport.pb.cc")
  target_include_directories(tracer_repl_rpc PUBLIC "${_generated}")
  target_link_libraries(tracer_repl_rpc PUBLIC gRPC::grpc++ protobuf::libprotobuf)
  add_library(tracer_repl_client STATIC "${CMAKE_CURRENT_SOURCE_DIR}/src/live_mock_command.cpp" "${_repl}/controller.cpp" "${_repl}/server_process.cpp" "${_repl}/owned_target.cpp" "${_repl}/local_perf.cpp" "${_repl}/events.cpp" "${_repl}/../object_snapshot.cpp" "${_repl}/background_events.cpp" "${_repl}/object_probe_package.cpp")
  target_include_directories(tracer_repl_client PUBLIC "${_repl}"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
  target_include_directories(tracer_repl_client SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
  target_link_libraries(tracer_repl_client PUBLIC tracer_repl_rpc tracer_repl_commands Threads::Threads
    PRIVATE SQLite::SQLite3 LLVM)
  target_include_directories(tracer_repl_client SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
  target_compile_options(tracer_repl_client PRIVATE -Wall -Wextra -Wpedantic)
  include(CheckCXXSourceCompiles)
  set(_saved_required_flags "${CMAKE_REQUIRED_FLAGS}")
  set(_saved_required_libraries "${CMAKE_REQUIRED_LIBRARIES}")
  set(CMAKE_REQUIRED_FLAGS "${CMAKE_REQUIRED_FLAGS} -std=c++17")
  check_cxx_source_compiles("#include <filesystem>\nint main(){return std::filesystem::current_path().empty();}" TRACER_REPL_FILESYSTEM_LINKS)
  if(NOT TRACER_REPL_FILESYSTEM_LINKS)
    set(CMAKE_REQUIRED_LIBRARIES stdc++fs)
    check_cxx_source_compiles("#include <filesystem>\nint main(){return std::filesystem::current_path().empty();}" TRACER_REPL_FILESYSTEM_ARCHIVE_LINKS)
    if(NOT TRACER_REPL_FILESYSTEM_ARCHIVE_LINKS)
      message(FATAL_ERROR "The native C++17 REPL requires a usable filesystem library")
    endif()
    target_link_libraries(tracer_repl_client PUBLIC stdc++fs)
  endif()
  set(CMAKE_REQUIRED_FLAGS "${_saved_required_flags}")
  set(CMAKE_REQUIRED_LIBRARIES "${_saved_required_libraries}")
  include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/TracerToolchain.cmake")
  target_include_directories(tracer_repl_client SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
  include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/TracerJitConfig.cmake")
  set(_src "${CMAKE_CURRENT_SOURCE_DIR}/src")
  add_library(tracer_module_index SHARED
    "${_src}/module_index.cpp" "${_src}/module_index_dwarf.cpp" "${_src}/module_index_headers.cpp")
  target_include_directories(tracer_module_index PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
  target_include_directories(tracer_module_index SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
  target_link_libraries(tracer_module_index PRIVATE LLVM SQLite::SQLite3)
  if(NOT TRACER_REPL_FILESYSTEM_LINKS)
    target_link_libraries(tracer_module_index PUBLIC stdc++fs)
  endif()
  if(TRACER_SDK_ROOT AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(tracer_module_index PRIVATE
      "-Wl,--push-state,--no-as-needed" rt pthread dl "-Wl,--pop-state")
  endif()
  if(NOT LLVM_ENABLE_RTTI)
    target_compile_options(tracer_module_index PRIVATE -fno-rtti)
  endif()
  target_compile_options(tracer_module_index PRIVATE -Wall -Wextra -Wpedantic)
  add_executable(clang-tracer-module "${_src}/module_index_cli.cpp")
  target_include_directories(clang-tracer-module SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS})
  target_link_libraries(clang-tracer-module PRIVATE tracer_module_index LLVM)
  target_link_libraries(tracer_repl_client PUBLIC tracer_module_index PRIVATE LLVM)
  install(TARGETS tracer_module_index clang-tracer-module
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT Runtime
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}" COMPONENT Runtime)
  install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/include/tracer/module_index.hpp"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/tracer" COMPONENT Development)
  add_executable(clang-tracer-prepare-injectors-native
    "${CMAKE_CURRENT_SOURCE_DIR}/src/prepare_injectors_main.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/prepare_elf_signature.cpp"
    "${_src}/prepare_package.cpp" "${_src}/module_index_prepare.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/cpp_resolver.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/header_context.cpp")
  target_include_directories(clang-tracer-prepare-injectors-native PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${PROJECT_BINARY_DIR}/generated")
  target_include_directories(clang-tracer-prepare-injectors-native SYSTEM PRIVATE
    ${LLVM_INCLUDE_DIRS} ${CLANG_INCLUDE_DIRS})
  target_compile_definitions(clang-tracer-prepare-injectors-native PRIVATE
    TRACER_CLANG_RESOURCE_DIR="${_tracer_resource_dir}"
    TRACER_PREPARE_BUILD_CXX="${CMAKE_CXX_COMPILER}")
  target_link_libraries(clang-tracer-prepare-injectors-native PRIVATE
    tracer_repl_rpc tracer_module_index clang-cpp LLVM)
  if(NOT TRACER_REPL_FILESYSTEM_LINKS)
    target_link_libraries(clang-tracer-prepare-injectors-native PRIVATE stdc++fs)
  endif()
  if(TRACER_SDK_ROOT AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(clang-tracer-prepare-injectors-native PRIVATE
      "-Wl,--push-state,--no-as-needed" rt pthread dl "-Wl,--pop-state")
  endif()
  file(RELATIVE_PATH _module_lib_relative "${CMAKE_INSTALL_FULL_BINDIR}" "${CMAKE_INSTALL_FULL_LIBDIR}")
  if(APPLE)
    set(_module_origin "@loader_path")
  else()
    set(_module_origin "$ORIGIN")
  endif()
  foreach(_target clang-tracer-prepare-injectors-native clang-tracer-module)
    set_target_properties(${_target} PROPERTIES INSTALL_RPATH_USE_LINK_PATH TRUE
      INSTALL_RPATH "${_module_origin}/${_module_lib_relative}")
  endforeach()
  set_target_properties(tracer_module_index PROPERTIES INSTALL_RPATH_USE_LINK_PATH TRUE)
  if(NOT LLVM_ENABLE_RTTI)
    target_compile_options(clang-tracer-prepare-injectors-native PRIVATE -fno-rtti)
  endif()
  install(TARGETS clang-tracer-prepare-injectors-native RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT Runtime)
  # Each executable uses the facade it was built against, even across upgrades.
  set(_repl_facade_headers "${_repl}/api.hpp" "${_repl}/event_value.hpp"
    "${_repl}/clang_tracer_repl_plugin.h" "${_repl}/clang_tracer_repl_plugin.hpp"
    "${_repl}/clang_tracer_agent_extension.hpp"
    "${_repl}/event_ranges.hpp" "${CMAKE_CURRENT_SOURCE_DIR}/include/tracer/module_index.hpp")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_repl_facade_headers}")
  set(_repl_facade_digests "")
  foreach(_header IN LISTS _repl_facade_headers)
    file(SHA256 "${_header}" _digest)
    string(APPEND _repl_facade_digests "${_digest}")
  endforeach()
  string(SHA256 _repl_facade_id "${_repl_facade_digests}")
  set(_repl_api_directory "${CMAKE_INSTALL_DATADIR}/clang-tracer/repl")
  set(_repl_facade_directory "${_repl_api_directory}/facade-${_repl_facade_id}")
  file(RELATIVE_PATH _repl_api_relative "${CMAKE_INSTALL_FULL_BINDIR}"
    "${CMAKE_INSTALL_FULL_DATADIR}/clang-tracer/repl/facade-${_repl_facade_id}/api.hpp")
  file(RELATIVE_PATH _repl_resource_relative "${CMAKE_INSTALL_FULL_BINDIR}"
    "${CMAKE_INSTALL_FULL_DATADIR}/clang-tracer/clang-resource")
  # Use the same configured SDK/sysroot/include profile as the injected agent.
  # Offered plugin objects are admitted only when the complete profiles match.
  set(_repl_compiler_arguments "${_tracer_jit_entries}")
  if(APPLE)
    execute_process(COMMAND xcrun --show-sdk-path OUTPUT_VARIABLE _sdk OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE _sdk_status)
    if(_sdk_status EQUAL 0)
      string(APPEND _repl_compiler_arguments "  \"-isysroot\", \"${_sdk}\",\n")
    endif()
  endif()
  configure_file("${_repl}/repl_config.hpp.in" "${_generated}/repl_config.hpp" @ONLY)
  add_executable(clang-tracer-repl-check "${_repl}/check.cpp" "${_repl}/completion.cpp" "${_repl}/record_mappings.cpp" "${_repl}/mapping_cache.cpp")
  target_include_directories(clang-tracer-repl-check SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS} ${CLANG_INCLUDE_DIRS})
  target_include_directories(clang-tracer-repl-check PRIVATE "${_repl}" "${CMAKE_CURRENT_SOURCE_DIR}/include")
  target_link_libraries(clang-tracer-repl-check PRIVATE clang-cpp LLVM)
  if(NOT TRACER_REPL_FILESYSTEM_LINKS)
    target_link_libraries(clang-tracer-repl-check PRIVATE stdc++fs)
  endif()
  if(TRACER_SDK_ROOT AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # LLVM's SDK DSOs have no RUNPATH; retain matching split libc companions.
    target_link_libraries(clang-tracer-repl-check PRIVATE
      "-Wl,--push-state,--no-as-needed" rt pthread dl "-Wl,--pop-state")
  endif()
  set_target_properties(clang-tracer-repl-check PROPERTIES INSTALL_RPATH_USE_LINK_PATH TRUE)
  add_executable(clang-tracer-repl "${_repl}/main.cpp" "${_repl}/interpreter.cpp" "${_repl}/completion.cpp" "${_repl}/record_mappings.cpp" "${_repl}/check_process.cpp" "${_repl}/check_session.cpp" "${_repl}/shell.cpp" "${_repl}/external_editor.cpp" "${_repl}/compiler_profile.cpp" "${_repl}/mapping_cache.cpp")
  target_sources(clang-tracer-repl PRIVATE "${_repl}/help.cpp" "${_repl}/syntax.cpp" "${_repl}/plugins.cpp"
    "${_repl}/plugin_package.cpp"
    "${_src}/native_plugins.cpp"
    "${_repl}/editor.cpp" "${_repl}/editor_completion.cpp")
  add_dependencies(clang-tracer-repl clang-tracer-repl-check clang-tracer-prepare-injectors-native)
  target_include_directories(clang-tracer-repl SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS} ${CLANG_INCLUDE_DIRS})
  target_include_directories(clang-tracer-repl PRIVATE "${_generated}")
  target_link_libraries(clang-tracer-repl PRIVATE tracer_repl_client replxx::replxx clang-cpp LLVM ${CMAKE_DL_LIBS})
  target_compile_options(clang-tracer-repl PRIVATE -Wall -Wextra -Wpedantic)
  set_target_properties(clang-tracer-repl PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF ENABLE_EXPORTS ON INSTALL_RPATH_USE_LINK_PATH TRUE
    INSTALL_RPATH "${_module_origin}/${_module_lib_relative}")
  if(NOT LLVM_ENABLE_RTTI)
    set_source_files_properties("${_repl}/interpreter.cpp" "${_repl}/completion.cpp"
      "${_repl}/controller.cpp" "${_repl}/local_perf.cpp" "${_repl}/plugins.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_cpp.cpp"
      "${_src}/native_plugins.cpp" PROPERTIES COMPILE_OPTIONS "-fno-rtti")
  endif()
  install(FILES ${_repl_facade_headers} DESTINATION "${_repl_facade_directory}" COMPONENT Runtime)
  install(TARGETS clang-tracer-repl clang-tracer-repl-check RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT Runtime)
  install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/include/tracer/launch.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/include/tracer/launch_call.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/include/tracer/launch_gate.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/include/tracer/override_target.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/include/tracer/instruction_trace.h"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/tracer" COMPONENT Runtime)
  install(FILES ${_repl_facade_headers} DESTINATION "${_repl_api_directory}" COMPONENT Runtime)
  option(TRACER_BUNDLE_CLANG_HEADERS "Install selected Clang builtin headers with the runtime" ON)
  if(TRACER_REPL_ONLY AND TRACER_BUNDLE_CLANG_HEADERS)
    install(DIRECTORY "${_tracer_resource_dir}/include"
      DESTINATION "${CMAKE_INSTALL_DATADIR}/clang-tracer/clang-resource" COMPONENT Runtime)
  endif()
  install(FILES "${tracer_replxx_SOURCE_DIR}/LICENSE.md" DESTINATION "${CMAKE_INSTALL_DOCDIR}/licenses" RENAME replxx.txt COMPONENT Runtime)
  install(FILES "${tracer_antlr_SOURCE_DIR}/LICENSE.txt" DESTINATION "${CMAKE_INSTALL_DOCDIR}/licenses" RENAME antlr4.txt COMPONENT Runtime)
  install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/LICENSES/LLVM.txt" DESTINATION "${CMAKE_INSTALL_DOCDIR}/licenses" COMPONENT Runtime)
  if(BUILD_TESTING)
    add_executable(repl-external-editor-tests tests/repl_external_editor.cpp "${_repl}/external_editor.cpp")
    target_include_directories(repl-external-editor-tests PRIVATE "${_repl}")
    if(NOT TRACER_REPL_FILESYSTEM_LINKS)
      target_link_libraries(repl-external-editor-tests PRIVATE stdc++fs)
    endif()
    add_test(NAME native_repl_external_editor COMMAND repl-external-editor-tests)
    add_executable(repl-range-tests tests/repl_ranges.cpp)
    target_include_directories(repl-range-tests PRIVATE "${_repl}")
    add_test(NAME native_repl_ranges COMMAND repl-range-tests)
    add_executable(repl-command-tests tests/repl_commands.cpp)
    target_link_libraries(repl-command-tests PRIVATE tracer_repl_commands)
    add_test(NAME native_repl_commands COMMAND repl-command-tests)
    add_executable(snapshot-limits-tests tests/snapshot_limits_tests.cpp)
    target_include_directories(snapshot-limits-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(snapshot-limits-tests PRIVATE tracer_repl_rpc)
    add_test(NAME native_snapshot_limits COMMAND snapshot-limits-tests)
    add_executable(repl-profile-tests tests/repl_profile.cpp "${_repl}/shell.cpp")
    target_link_libraries(repl-profile-tests PRIVATE tracer_repl_client)
    add_test(NAME native_repl_profile COMMAND repl-profile-tests)
    set_tests_properties(native_repl_profile PROPERTIES TIMEOUT 20)
    add_executable(repl-client-tests tests/repl_client.cpp)
    target_link_libraries(repl-client-tests PRIVATE tracer_repl_client SQLite::SQLite3)
    add_test(NAME native_repl_client COMMAND repl-client-tests)
    set_tests_properties(native_repl_client PROPERTIES TIMEOUT 30)
    add_executable(repl-value-tests tests/repl_values.cpp)
    target_link_libraries(repl-value-tests PRIVATE tracer_repl_client)
    add_test(NAME native_repl_values COMMAND repl-value-tests)
    if(TARGET generate-context-schema AND _snapshot_recursive_generated)
      # Captures records that contain themselves with the generated codec and
      # reads them back with the REPL's snapshot decoder.
      add_executable(repl-recursive-snapshot-tests tests/repl_recursive_snapshots.cpp
        "${CMAKE_CURRENT_SOURCE_DIR}/src/bounded_proto.cpp" ${_snapshot_recursive_generated})
      target_include_directories(repl-recursive-snapshot-tests PRIVATE
        "${CMAKE_CURRENT_BINARY_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}/tests")
      target_link_libraries(repl-recursive-snapshot-tests PRIVATE tracer_repl_client)
      add_test(NAME native_repl_recursive_snapshots COMMAND repl-recursive-snapshot-tests)
      set_tests_properties(native_repl_recursive_snapshots PROPERTIES TIMEOUT 60)
    endif()
    add_executable(repl-snapshot-storage-tests tests/value_snapshot_storage.cpp "${CMAKE_CURRENT_SOURCE_DIR}/src/value_snapshot_storage.cpp")
    target_include_directories(repl-snapshot-storage-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(repl-snapshot-storage-tests PRIVATE Threads::Threads)
    add_test(NAME native_repl_snapshot_storage COMMAND repl-snapshot-storage-tests)
    set_tests_properties(native_repl_snapshot_storage PROPERTIES TIMEOUT 30)
    add_executable(repl-cpp-tests tests/repl_cpp.cpp "${_repl}/interpreter.cpp" "${_repl}/completion.cpp" "${_repl}/record_mappings.cpp" "${_repl}/check_process.cpp" "${_repl}/check_session.cpp" "${_repl}/shell.cpp" "${_repl}/compiler_profile.cpp" "${_repl}/mapping_cache.cpp")
    add_dependencies(repl-cpp-tests clang-tracer-repl-check)
    target_include_directories(repl-cpp-tests SYSTEM PRIVATE ${LLVM_INCLUDE_DIRS} ${CLANG_INCLUDE_DIRS})
    target_include_directories(repl-cpp-tests PRIVATE "${_generated}")
    target_link_libraries(repl-cpp-tests PRIVATE tracer_repl_client clang-cpp LLVM ${CMAKE_DL_LIBS})
    set_target_properties(repl-cpp-tests PROPERTIES ENABLE_EXPORTS ON)
    add_test(NAME native_repl_cpp COMMAND repl-cpp-tests)
    set_tests_properties(native_repl_cpp PROPERTIES TIMEOUT 60)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME native_repl_edit
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_edit.py"
        $<TARGET_FILE:clang-tracer-repl>)
    set_tests_properties(native_repl_edit PROPERTIES TIMEOUT 120)
    add_test(NAME native_repl_temporary_vectors
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_temporary_vectors.py"
        $<TARGET_FILE:clang-tracer-repl>)
    set_tests_properties(native_repl_temporary_vectors PROPERTIES TIMEOUT 180)
    add_test(NAME native_repl_array_expressions
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_array_expressions.py"
        $<TARGET_FILE:clang-tracer-repl>)
    set_tests_properties(native_repl_array_expressions PROPERTIES TIMEOUT 120)
    add_test(NAME native_repl_plugins
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_plugins.py"
        $<TARGET_FILE:clang-tracer-repl> "${CMAKE_CURRENT_SOURCE_DIR}/examples/jit-plugin-globals")
    set_tests_properties(native_repl_plugins PROPERTIES TIMEOUT 90)
    add_test(NAME native_repl_agent_attach_rpc
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_agent_attach_rpc.py"
        $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:repl-client-tests>)
    set_tests_properties(native_repl_agent_attach_rpc PROPERTIES TIMEOUT 45)
    add_test(NAME native_repl_checker_session
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_checker_session.py"
        $<TARGET_FILE:clang-tracer-repl-check>)
    set_tests_properties(native_repl_checker_session PROPERTIES TIMEOUT 90)
    add_test(NAME native_repl_console
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_console.py"
        $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:repl-client-tests>)
    set_tests_properties(native_repl_console PROPERTIES TIMEOUT 90)
    add_test(NAME native_repl_terminal
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_terminal.py"
        $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:repl-client-tests>)
    set_tests_properties(native_repl_terminal PROPERTIES TIMEOUT 120)
    add_test(NAME native_repl_history
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_history.py"
        $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:repl-client-tests>)
    set_tests_properties(native_repl_history PROPERTIES TIMEOUT 120)
    add_test(NAME native_repl_auto_records
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_auto_records.py"
        $<TARGET_FILE:clang-tracer-repl>)
    set_tests_properties(native_repl_auto_records PROPERTIES TIMEOUT 240)
    add_test(NAME native_repl_header_reuse
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_header_reuse.py"
        $<TARGET_FILE:clang-tracer-repl>)
    set_tests_properties(native_repl_header_reuse PROPERTIES TIMEOUT 240)
    if(NOT TRACER_REPL_ONLY AND (TARGET clang_tracer_agent OR TARGET clang_tracer_object_cache_arm))
      if(TARGET clang_tracer_object_cache_arm)
        set(_object_cache_agent clang_tracer_object_cache_arm)
        set(_object_test_rendezvous --rendezvous arm_rendezvous)
        set(_object_test_arch_flags)
      else()
        set(_object_cache_agent clang_tracer_agent)
        set(_object_test_rendezvous)
        set(_object_test_arch_flags -fcf-protection=none)
        add_test(NAME native_repl_shared_context_failures
          COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_shared_context_failures.sh"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:clang_tracer_agent> "${CMAKE_CXX_COMPILER}")
        set_tests_properties(native_repl_shared_context_failures PROPERTIES TIMEOUT 900)
      endif()
      foreach(_snapshot_case object_snapshots object_snapshot_unwind)
        set(_snapshot_target repl-${_snapshot_case}-target)
        set(_snapshot_source "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/${_snapshot_case}")
        set(_snapshot_dir "${CMAKE_CURRENT_BINARY_DIR}/${_snapshot_case}/$<CONFIG>")
        set(_snapshot_options)
        add_executable(${_snapshot_target} "${_snapshot_source}/state.cpp")
        set_target_properties(${_snapshot_target} PROPERTIES CXX_STANDARD 17 OUTPUT_NAME fixture
          RUNTIME_OUTPUT_DIRECTORY "${_snapshot_dir}" INTERPROCEDURAL_OPTIMIZATION OFF)
        target_compile_options(${_snapshot_target} PRIVATE -g -O0 -pthread -fno-omit-frame-pointer
          ${_object_test_arch_flags})
        target_link_libraries(${_snapshot_target} PRIVATE Threads::Threads)
        foreach(_snapshot_file state.cpp state.hpp)
          file(GENERATE OUTPUT "${_snapshot_dir}/${_snapshot_file}"
            INPUT "${_snapshot_source}/${_snapshot_file}")
        endforeach()
        if(_snapshot_case STREQUAL "object_snapshots")
          file(GENERATE OUTPUT "${_snapshot_dir}/policy.hpp" INPUT "${_snapshot_source}/policy.hpp")
          set(_snapshot_options --registered-any)
        elseif(TARGET clang_tracer_object_cache_arm)
          target_link_options(${_snapshot_target} PRIVATE "LINKER:--build-id=none")
          set(_snapshot_options --reexec --check-failed-start)
        else()
          set(_snapshot_options --check-failed-start)
        endif()
        file(GENERATE OUTPUT "${_snapshot_dir}/compile_commands.json" CONTENT
          "[{\"directory\":\"${_snapshot_dir}\",\"file\":\"state.cpp\",\"arguments\":[\"${CMAKE_CXX_COMPILER}\",\"-std=c++17\",\"-pthread\",\"-g\",\"-O0\",\"-c\",\"state.cpp\"]}]\n")
        add_test(NAME native_repl_${_snapshot_case}
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_${_snapshot_case}.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:${_object_cache_agent}> "${_snapshot_dir}" ${_snapshot_options})
        set_tests_properties(native_repl_${_snapshot_case} PROPERTIES TIMEOUT 150)
      endforeach()
      if(TARGET clang_tracer_object_cache_arm)
        set(_runtime_call_arch_flags -mbranch-protection=standard)
      else()
        set(_runtime_call_arch_flags -fcf-protection=none)
      endif()
      set(_writer_entry_cases writer_entry)
      if(TARGET clang_tracer_agent)
        include(CheckLinkerFlag)
        check_linker_flag(CXX "LINKER:-z,ibtplt" TRACER_HAS_IBT_PLT)
        list(APPEND _writer_entry_cases stored_writer)
      endif()
      foreach(_case IN LISTS _writer_entry_cases)
        string(REPLACE "_" "-" _target_suffix "${_case}")
        set(_fixture repl-object-${_target_suffix}-target)
        add_executable(${_fixture}
          tests/fixtures/object_writer_entry/writer.cpp
          tests/fixtures/object_writer_entry/dispatch.cpp
          tests/fixtures/object_writer_entry/main.cpp)
        set_target_properties(${_fixture} PROPERTIES CXX_STANDARD 17 INTERPROCEDURAL_OPTIMIZATION OFF)
        target_compile_options(${_fixture} PRIVATE -g -O2 -falign-functions=16)
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
          target_compile_options(${_fixture} PRIVATE -fstandalone-debug)
        endif()
        target_link_options(${_fixture} PRIVATE "LINKER:--build-id=sha1")
        if(_case STREQUAL "stored_writer")
          target_compile_definitions(${_fixture} PRIVATE TRACE_STORED_WRITER)
          target_compile_options(${_fixture} PRIVATE -fno-pie)
          target_link_options(${_fixture} PRIVATE -no-pie)
          if(TRACER_HAS_IBT_PLT)
            target_compile_options(${_fixture} PRIVATE -fcf-protection=branch)
            target_link_options(${_fixture} PRIVATE "LINKER:-z,ibtplt")
          endif()
        else()
          target_compile_options(${_fixture} PRIVATE -fPIE ${_runtime_call_arch_flags})
          target_link_options(${_fixture} PRIVATE -pie)
        endif()
        add_test(NAME native_repl_object_${_case}
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_writer_entry.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:${_object_cache_agent}> $<TARGET_FILE:${_fixture}>)
        set_tests_properties(native_repl_object_${_case} PROPERTIES TIMEOUT 120)
      endforeach()
      foreach(_plugin_value 19 23)
        set(_runtime_plugin repl-object-runtime-plugin-${_plugin_value})
        add_library(${_runtime_plugin} SHARED tests/fixtures/object_plan/runtime_plugin.cpp)
        target_compile_options(${_runtime_plugin} PRIVATE -g -O2 ${_runtime_call_arch_flags})
        target_link_options(${_runtime_plugin} PRIVATE "LINKER:--build-id=sha1")
        target_compile_definitions(${_runtime_plugin} PRIVATE TRACE_TEST_PLUGIN_VALUE=${_plugin_value})
      endforeach()
      foreach(_dispatch direct indirect shared tail nested namespace selected_dso discovered_nonleaf discovered_dso discovered_namespace)
        set(_runtime_fixture repl-object-runtime-${_dispatch}-target)
        add_executable(${_runtime_fixture}
          tests/fixtures/object_plan/record.cpp tests/fixtures/object_plan/indirect.cpp)
        set_target_properties(${_runtime_fixture} PROPERTIES
          CXX_STANDARD 17 INTERPROCEDURAL_OPTIMIZATION OFF)
        target_compile_options(${_runtime_fixture} PRIVATE -g -O2 -fPIE -fomit-frame-pointer
          -fno-optimize-sibling-calls ${_runtime_call_arch_flags})
        target_link_options(${_runtime_fixture} PRIVATE -pie "LINKER:--build-id=sha1")
        set(_runtime_plugin_args)
        set(_runtime_mode ${_dispatch})
        if(_dispatch STREQUAL "direct")
          target_compile_definitions(${_runtime_fixture} PRIVATE TRACE_TEST_RUNTIME_DIRECT)
        elseif(_dispatch STREQUAL "indirect")
          target_compile_definitions(${_runtime_fixture} PRIVATE TRACE_TEST_MULTI_INDIRECT)
        elseif(_dispatch STREQUAL "tail")
          target_compile_definitions(${_runtime_fixture} PRIVATE TRACE_TEST_RUNTIME_TAIL)
        elseif(_dispatch STREQUAL "nested")
          target_compile_definitions(${_runtime_fixture} PRIVATE TRACE_TEST_RUNTIME_NESTED)
        elseif(_dispatch STREQUAL "discovered_nonleaf")
          target_compile_definitions(${_runtime_fixture} PRIVATE TRACE_TEST_RUNTIME_DISCOVERED_NONLEAF)
        else()
          target_compile_definitions(${_runtime_fixture} PRIVATE TRACE_TEST_RUNTIME_DSO)
          if(_dispatch STREQUAL "namespace")
            target_compile_definitions(${_runtime_fixture} PRIVATE TRACE_TEST_RUNTIME_NAMESPACE)
            set(_runtime_mode shared)
          endif()
          target_link_libraries(${_runtime_fixture} PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
          set(_runtime_plugin_args --plugin $<TARGET_FILE:repl-object-runtime-plugin-23>)
          if(_dispatch STREQUAL "selected_dso")
            target_compile_definitions(${_runtime_fixture} PRIVATE TRACE_TEST_RUNTIME_SELECTED_DSO)
          elseif(_dispatch MATCHES "^discovered_(dso|namespace)$")
            target_compile_definitions(${_runtime_fixture} PRIVATE TRACE_TEST_RUNTIME_DISCOVERED_DSO)
            set(_runtime_mode discovered_dso)
            if(_dispatch STREQUAL "discovered_namespace")
              target_compile_definitions(${_runtime_fixture} PRIVATE TRACE_TEST_RUNTIME_NAMESPACE)
            endif()
          else()
            list(APPEND _runtime_plugin_args --plugin $<TARGET_FILE:repl-object-runtime-plugin-19>)
          endif()
        endif()
        add_test(NAME native_repl_object_runtime_${_dispatch}
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_indirect.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:${_object_cache_agent}> $<TARGET_FILE:${_runtime_fixture}>
            --runtime ${_runtime_mode} --cfi ${_runtime_plugin_args})
        set_tests_properties(native_repl_object_runtime_${_dispatch} PROPERTIES TIMEOUT 120)
      endforeach()
      add_test(NAME native_repl_object_runtime_limit
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_indirect.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:${_object_cache_agent}> $<TARGET_FILE:repl-object-runtime-indirect-target>
          --runtime indirect --bounded --cfi)
      set_tests_properties(native_repl_object_runtime_limit PROPERTIES TIMEOUT 120)
      add_test(NAME native_repl_object_runtime_tail_limit
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_indirect.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:${_object_cache_agent}> $<TARGET_FILE:repl-object-runtime-tail-target>
          --runtime tail --bounded --cfi)
      set_tests_properties(native_repl_object_runtime_tail_limit PROPERTIES TIMEOUT 120)
      foreach(_inline_region collection disjoint)
        set(_inline_target repl-object-inline-${_inline_region}-target)
        set(_inline_args)
        add_executable(${_inline_target} tests/fixtures/object_aarch64/collection.cpp)
        set_target_properties(${_inline_target} PROPERTIES CXX_STANDARD 17
          INTERPROCEDURAL_OPTIMIZATION OFF)
        target_compile_options(${_inline_target} PRIVATE -g -O2 -fPIE
          -fno-optimize-sibling-calls ${_object_test_arch_flags})
        target_compile_definitions(${_inline_target} PRIVATE TRACE_TEST_INLINE_MUTATION)
        target_link_options(${_inline_target} PRIVATE -pie "LINKER:--build-id=sha1")
        if(_inline_region STREQUAL "disjoint")
          target_compile_definitions(${_inline_target} PRIVATE TRACE_TEST_DISJOINT_MUTATION)
          set(_inline_args --disjoint)
        endif()
        add_test(NAME native_repl_inline_${_inline_region}
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_inline_collection.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:${_object_cache_agent}> $<TARGET_FILE:${_inline_target}> ${_inline_args})
        set_tests_properties(native_repl_inline_${_inline_region} PROPERTIES TIMEOUT 180)
      endforeach()
      foreach(_pointee raw unique shared)
        set(_pointee_target repl-object-pointee-target)
        set(_pointee_test native_repl_object_pointee)
        if(NOT _pointee STREQUAL "raw")
          set(_pointee_target repl-object-pointee-${_pointee}-target)
          string(APPEND _pointee_test "_${_pointee}")
        endif()
        add_executable(${_pointee_target} tests/fixtures/object_aarch64/pointee.cpp)
        set_target_properties(${_pointee_target} PROPERTIES CXX_STANDARD 17
          INTERPROCEDURAL_OPTIMIZATION OFF)
        target_compile_options(${_pointee_target} PRIVATE -g -O2 -fPIE
          -fno-optimize-sibling-calls ${_object_test_arch_flags})
        target_link_options(${_pointee_target} PRIVATE -pie "LINKER:--build-id=sha1")
        if(NOT _pointee STREQUAL "raw")
          string(TOUPPER "${_pointee}" _pointee_kind)
          target_compile_definitions(${_pointee_target} PRIVATE TRACE_TEST_${_pointee_kind}_POINTEE)
        endif()
        add_test(NAME ${_pointee_test}
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_pointee.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:${_object_cache_agent}> $<TARGET_FILE:${_pointee_target}>)
        set_tests_properties(${_pointee_test} PROPERTIES TIMEOUT 180)
      endforeach()
      if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
        add_executable(repl-object-structural-target tests/fixtures/object_structural.cpp)
        set_target_properties(repl-object-structural-target PROPERTIES CXX_STANDARD 17
          INTERPROCEDURAL_OPTIMIZATION OFF)
        target_compile_options(repl-object-structural-target PRIVATE -g -O2 -fPIE
          -fno-omit-frame-pointer ${_object_test_arch_flags})
        target_link_options(repl-object-structural-target PRIVATE -pie "LINKER:--build-id=sha1")
        foreach(_backend ptrace code-cache)
          set(_test "native_repl_object_structural_${_backend}")
          add_test(NAME ${_test}
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_structural.py"
              $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
              $<TARGET_FILE:${_object_cache_agent}> $<TARGET_FILE:repl-object-structural-target>
              --backend ${_backend})
          set_tests_properties(${_test} PROPERTIES TIMEOUT 120)
        endforeach()
        add_executable(repl-object-value-writes-target tests/fixtures/object_value_writes.cpp)
        set_target_properties(repl-object-value-writes-target PROPERTIES CXX_STANDARD 17
          INTERPROCEDURAL_OPTIMIZATION OFF)
        target_compile_options(repl-object-value-writes-target PRIVATE -g -O2 -fPIE
          -fno-omit-frame-pointer ${_object_test_arch_flags})
        target_link_options(repl-object-value-writes-target PRIVATE -pie "LINKER:--build-id=sha1")
        foreach(_backend ptrace code-cache)
          set(_value_cases short_text long_text variant_value variant_text any_inline any_heap any_text)
          if(_backend STREQUAL "code-cache")
            list(APPEND _value_cases delegated_text)
          endif()
          foreach(_case IN LISTS _value_cases)
            set(_test "native_repl_object_value_${_case}_${_backend}")
            add_test(NAME ${_test}
              COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_value_writes.py"
                $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
                $<TARGET_FILE:${_object_cache_agent}> $<TARGET_FILE:repl-object-value-writes-target>
                ${_case} --backend ${_backend})
            set_tests_properties(${_test} PROPERTIES TIMEOUT 120)
          endforeach()
        endforeach()
        add_executable(repl-object-nested-union-target tests/fixtures/object_nested_union.cpp)
        set_target_properties(repl-object-nested-union-target PROPERTIES CXX_STANDARD 17
          INTERPROCEDURAL_OPTIMIZATION OFF)
        target_compile_options(repl-object-nested-union-target PRIVATE -g -O2 -fPIE
          -fno-omit-frame-pointer ${_object_test_arch_flags})
        target_link_options(repl-object-nested-union-target PRIVATE -pie "LINKER:--build-id=sha1")
        foreach(_backend ptrace code-cache)
          foreach(_case wide wide_member wide_leaf tagged unknown switch pair lifecycle)
            set(_options)
            set(_scenario ${_case})
            if(_case STREQUAL "lifecycle")
              set(_scenario tagged)
              set(_options --lifecycle)
            endif()
            set(_test "native_repl_object_nested_union_${_case}_${_backend}")
            add_test(NAME ${_test}
              COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_nested_union.py"
                $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
                $<TARGET_FILE:${_object_cache_agent}> $<TARGET_FILE:repl-object-nested-union-target>
                ${_scenario} --backend ${_backend} ${_options})
            set_tests_properties(${_test} PROPERTIES TIMEOUT 120)
          endforeach()
        endforeach()
        set(_map_fixture_source "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/object_map")
        foreach(_map_kind ordered hash)
          set(_map_target "repl-object-${_map_kind}-map-target")
          set(_map_dir "${CMAKE_CURRENT_BINARY_DIR}/object-${_map_kind}-map/$<CONFIG>")
          add_executable(${_map_target} "${_map_fixture_source}/portfolio.cpp")
          set_target_properties(${_map_target} PROPERTIES CXX_STANDARD 17 OUTPUT_NAME portfolio
            RUNTIME_OUTPUT_DIRECTORY "${_map_dir}" INTERPROCEDURAL_OPTIMIZATION OFF)
          target_compile_options(${_map_target} PRIVATE -g -O2 -fPIE -fno-omit-frame-pointer
            ${_object_test_arch_flags} $<$<CXX_COMPILER_ID:GNU>:-fno-reorder-blocks-and-partition>)
          target_link_options(${_map_target} PRIVATE -pie "LINKER:--build-id=sha1")
          target_compile_definitions(${_map_target} PRIVATE TRACER_TEST_WIDE_FIELD)
          set(_map_options --map --wide)
          if(_map_kind STREQUAL "hash")
            target_compile_definitions(${_map_target} PRIVATE TRACER_TEST_HASH_MAP)
            list(APPEND _map_options --hash-map)
          endif()
          foreach(_file portfolio.cpp portfolio.hpp)
            file(GENERATE OUTPUT "${_map_dir}/${_file}" INPUT "${_map_fixture_source}/${_file}")
          endforeach()
          foreach(_backend ptrace code-cache)
            set(_map_test "native_repl_object_${_map_kind}_map_${_backend}")
            add_test(NAME ${_map_test}
              COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_vector.py"
                $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
                $<TARGET_FILE:${_object_cache_agent}> "${_map_dir}" ${_map_options} --backend ${_backend})
            set_tests_properties(${_map_test} PROPERTIES TIMEOUT 120)
            add_test(NAME ${_map_test}_logical
              COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_vector.py"
                $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
                $<TARGET_FILE:${_object_cache_agent}> "${_map_dir}" ${_map_options} --backend ${_backend} --logical)
            set_tests_properties(${_map_test}_logical PROPERTIES TIMEOUT 120)
          endforeach()
        endforeach()
      endif()
      add_executable(repl-object-signal-window-target tests/fixtures/object_aarch64/signal_window.cpp)
      set_target_properties(repl-object-signal-window-target PROPERTIES CXX_STANDARD 17
        INTERPROCEDURAL_OPTIMIZATION OFF)
      target_compile_options(repl-object-signal-window-target PRIVATE -g -O2 -fPIE
        -fno-optimize-sibling-calls ${_object_test_arch_flags})
      target_link_options(repl-object-signal-window-target PRIVATE -pie "LINKER:--build-id=sha1")
      add_test(NAME native_repl_object_signal_window
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_signal_window.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:${_object_cache_agent}> $<TARGET_FILE:repl-object-signal-window-target>)
      set_tests_properties(native_repl_object_signal_window PROPERTIES TIMEOUT 180)
      add_test(NAME native_repl_object_signal_window_oneshot_kernel
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_signal_window.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:${_object_cache_agent}> $<TARGET_FILE:repl-object-signal-window-target> oneshot-kernel)
      set_tests_properties(native_repl_object_signal_window_oneshot_kernel PROPERTIES TIMEOUT 60)
      foreach(_shared_kind storage scalar)
        set(_shared_fixture repl-object-shared-${_shared_kind}-target)
        set(_shared_args)
        add_executable(${_shared_fixture} tests/fixtures/object_aarch64/shared_storage.cpp)
        set_target_properties(${_shared_fixture} PROPERTIES CXX_STANDARD 17
          INTERPROCEDURAL_OPTIMIZATION OFF)
        target_compile_options(${_shared_fixture} PRIVATE -g -O2 -fPIE
          -fno-optimize-sibling-calls ${_object_test_arch_flags})
        if(_shared_kind STREQUAL "scalar")
          target_compile_definitions(${_shared_fixture} PRIVATE TRACE_TEST_SHARED_SCALAR)
          set(_shared_args --caller-lock)
        elseif(TARGET clang_tracer_object_cache_arm)
          target_compile_options(${_shared_fixture} PRIVATE -march=armv8.1-a+lse)
        endif()
        target_link_options(${_shared_fixture} PRIVATE -pie "LINKER:--build-id=sha1")
        add_test(NAME native_repl_object_shared_${_shared_kind}
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_shared_storage.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:${_object_cache_agent}> $<TARGET_FILE:${_shared_fixture}> ${_shared_args})
        set_tests_properties(native_repl_object_shared_${_shared_kind} PROPERTIES TIMEOUT 180)
      endforeach()
      if(TARGET clang_tracer_object_cache_arm)
        add_executable(repl-object-arm-parked-fault-target tests/fixtures/object_aarch64/fault.cpp)
        set_target_properties(repl-object-arm-parked-fault-target PROPERTIES CXX_STANDARD 17
          INTERPROCEDURAL_OPTIMIZATION OFF)
        target_compile_definitions(repl-object-arm-parked-fault-target PRIVATE TRACE_ARM_TEST_RENDEZVOUS)
        target_compile_options(repl-object-arm-parked-fault-target PRIVATE -g -O2 -fPIE
          -fno-optimize-sibling-calls)
        target_link_options(repl-object-arm-parked-fault-target PRIVATE -pie "LINKER:--build-id=sha1")
        add_test(NAME native_repl_object_static_active_reclaim
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_runtime_prefix_detach.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:${_object_cache_agent}> $<TARGET_FILE:repl-object-arm-parked-fault-target> --arm-static)
        set_tests_properties(native_repl_object_static_active_reclaim PROPERTIES TIMEOUT 120)
      endif()
      if(TARGET clang_tracer_agent)
        foreach(_call_fixture repl-object-runtime-prefix-target repl-object-runtime-memory-target)
          add_executable(${_call_fixture}
            tests/fixtures/object_plan/record.cpp tests/fixtures/object_plan/runtime_prefix.cpp)
          target_compile_options(${_call_fixture} PRIVATE -g -O2 -fPIE -fcf-protection=none)
          target_link_options(${_call_fixture} PRIVATE -pie "LINKER:--build-id=sha1")
          target_link_libraries(${_call_fixture} PRIVATE Threads::Threads)
        endforeach()
        target_compile_definitions(repl-object-runtime-memory-target PRIVATE TRACE_TEST_RUNTIME_MEMORY)
        add_test(NAME native_repl_object_runtime_prefix_detach
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_runtime_prefix_detach.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-object-runtime-prefix-target>)
        set_tests_properties(native_repl_object_runtime_prefix_detach PROPERTIES TIMEOUT 120)
        add_test(NAME native_repl_object_static_active_reclaim
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_runtime_prefix_detach.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-object-runtime-prefix-target> --static)
        set_tests_properties(native_repl_object_static_active_reclaim PROPERTIES TIMEOUT 120)
        add_test(NAME native_repl_object_runtime_active_reclaim
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_runtime_prefix_detach.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-object-runtime-prefix-target> --callee)
        set_tests_properties(native_repl_object_runtime_active_reclaim PROPERTIES TIMEOUT 120)
        add_test(NAME native_repl_object_runtime_memory_detach
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_runtime_prefix_detach.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-object-runtime-memory-target>)
        set_tests_properties(native_repl_object_runtime_memory_detach PROPERTIES TIMEOUT 120)
      endif()
      add_executable(repl-object-reexec-target
        tests/fixtures/object_plan/reexec.cpp tests/fixtures/object_plan/record.cpp)
      set_target_properties(repl-object-reexec-target PROPERTIES CXX_STANDARD 17
        INTERPROCEDURAL_OPTIMIZATION OFF)
      target_compile_options(repl-object-reexec-target PRIVATE -g -O2 -fPIE
        -fno-optimize-sibling-calls ${_object_test_arch_flags})
      target_link_options(repl-object-reexec-target PRIVATE -pie)
      set(_object_reexec_args)
      if(TARGET clang_tracer_object_cache_arm)
        set(_object_reexec_args --object-watch $<TARGET_FILE:clang-tracer-object-watch>)
      endif()
      add_test(NAME native_repl_code_cache_reexec
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_reexec.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:${_object_cache_agent}> $<TARGET_FILE:repl-object-reexec-target> ${_object_reexec_args})
      set_tests_properties(native_repl_code_cache_reexec PROPERTIES TIMEOUT 100)
      set(_object_overlap_cases ordered external)
      if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
        list(APPEND _object_overlap_cases idle_attach worker_attach sve_state sme_state)
      endif()
      foreach(_object_case IN LISTS _object_overlap_cases)
        set(_object_overlap_args --${_object_case} ${_object_test_rendezvous})
        if(_object_case STREQUAL "external")
          set(_object_source tests/fixtures/object_overlap/external.cpp)
        else()
          set(_object_source tests/fixtures/object_overlap/fixture.cpp)
        endif()
        set(_object_target repl-object-${_object_case}-target)
        set(_object_fixture_dir "${CMAKE_CURRENT_BINARY_DIR}/object-${_object_case}-fixture/$<CONFIG>")
        file(GENERATE OUTPUT "${_object_fixture_dir}/fixture.cpp"
          INPUT "${CMAKE_CURRENT_SOURCE_DIR}/${_object_source}")
        add_executable(${_object_target} "${_object_source}")
        set_target_properties(${_object_target} PROPERTIES CXX_STANDARD 17 OUTPUT_NAME fixture
          RUNTIME_OUTPUT_DIRECTORY "${_object_fixture_dir}")
        target_compile_options(${_object_target} PRIVATE -g -O2 -fno-inline
          ${_object_test_arch_flags})
        if(_object_case MATCHES "^(idle_attach|worker_attach|sve_state|sme_state)$")
          target_compile_definitions(${_object_target} PRIVATE TRACE_TEST_IDLE_ATTACH)
          set(_object_overlap_args --ordered)
          if(_object_case STREQUAL "worker_attach")
            target_compile_definitions(${_object_target} PRIVATE TRACE_TEST_WORKER_ATTACH)
            list(APPEND _object_overlap_args --worker-attach)
          elseif(_object_case STREQUAL "sve_state")
            target_compile_definitions(${_object_target} PRIVATE TRACE_TEST_SVE_STATE)
            target_compile_options(${_object_target} PRIVATE -march=armv8.2-a+sve)
            list(APPEND _object_overlap_args --sve-state)
          elseif(_object_case STREQUAL "sme_state")
            target_compile_definitions(${_object_target} PRIVATE TRACE_TEST_SME_STATE)
            target_compile_options(${_object_target} PRIVATE -march=armv9-a+sme2)
            list(APPEND _object_overlap_args --sme-state)
          endif()
        endif()
        target_link_libraries(${_object_target} PRIVATE Threads::Threads)
        add_test(NAME native_repl_code_cache_${_object_case}
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_overlap.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:${_object_cache_agent}> $<TARGET_FILE_DIR:${_object_target}>
            ${_object_overlap_args})
        set_tests_properties(native_repl_code_cache_${_object_case} PROPERTIES TIMEOUT 100)
        if(_object_case MATCHES "^(sve_state|sme_state)$")
          set_tests_properties(native_repl_code_cache_${_object_case} PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77)
        endif()
      endforeach()
    endif()
    if(NOT TRACER_REPL_ONLY AND TARGET clang_tracer_agent)
      add_test(NAME native_repl_module_index
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_module_index.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent> --module-tool $<TARGET_FILE:clang-tracer-module>
          --compiler "${CMAKE_CXX_COMPILER}")
      set_tests_properties(native_repl_module_index PROPERTIES TIMEOUT 240)
      add_test(NAME native_repl_class_preparation
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_class_preparation.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent> --module-tool $<TARGET_FILE:clang-tracer-module>
          --compiler "${CMAKE_CXX_COMPILER}")
      set_tests_properties(native_repl_class_preparation PROPERTIES TIMEOUT 600)
      add_test(NAME native_repl_partial_capture
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_partial_capture.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent> --module-tool $<TARGET_FILE:clang-tracer-module>
          --compiler "${CMAKE_CXX_COMPILER}")
      set_tests_properties(native_repl_partial_capture PROPERTIES TIMEOUT 600)
      add_test(NAME native_repl_recursive_capture
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_recursive_capture.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent> --compiler "${CMAKE_CXX_COMPILER}")
      set_tests_properties(native_repl_recursive_capture PROPERTIES TIMEOUT 600)
      add_test(NAME native_repl_aliases
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_aliases.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --module-tool $<TARGET_FILE:clang-tracer-module> --compiler "${CMAKE_CXX_COMPILER}")
      set_tests_properties(native_repl_aliases PROPERTIES TIMEOUT 240)
      add_test(NAME native_repl_nested_receivers
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_nested_receivers.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent> --compiler "${CMAKE_CXX_COMPILER}")
      set_tests_properties(native_repl_nested_receivers PROPERTIES TIMEOUT 300)
      add_executable(repl-launch-target tests/fixtures/repl_launch.cpp)
      target_include_directories(repl-launch-target PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
      target_compile_options(repl-launch-target PRIVATE -g -O0 -fno-omit-frame-pointer -fcf-protection=none)
      add_test(NAME native_repl_launch_integration
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_launch_integration.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:repl-launch-target>)
      set_tests_properties(native_repl_launch_integration PROPERTIES TIMEOUT 120)
      if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        add_library(repl-followup-import SHARED tests/fixtures/repl_followup_import.cpp)
        add_library(repl-followup-watch SHARED tests/fixtures/repl_followup_import.cpp)
        set_target_properties(repl-followup-watch PROPERTIES PREFIX "" OUTPUT_NAME watch)
        add_executable(repl-followup-target tests/fixtures/repl_followups.cpp)
        target_include_directories(repl-followup-target PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_compile_options(repl-followup-target PRIVATE -g -O0 -fno-omit-frame-pointer -fcf-protection=none)
        target_link_options(repl-followup-target PRIVATE -rdynamic "LINKER:-z,now")
        target_link_libraries(repl-followup-target PRIVATE repl-followup-import ${CMAKE_DL_LIBS} Threads::Threads)
        add_test(NAME native_repl_followups
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_followups_integration.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-followup-target>
            $<TARGET_FILE:repl-followup-watch> $<TARGET_FILE:clang_tracer_launch_preload>)
        set_tests_properties(native_repl_followups PROPERTIES TIMEOUT 150)
      endif()
      add_executable(repl-local-perf-target tests/fixtures/repl_local_perf.cpp)
      target_include_directories(repl-local-perf-target PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
      target_link_libraries(repl-local-perf-target PRIVATE Threads::Threads)
      set(TRACER_SYSCALL_TEST_LAUNCHER "" CACHE FILEPATH
        "Optional CAP_PERFMON launcher for the syscall tracing integration test")
      foreach(mode cpu syscalls)
        set(_perf_test_launcher "")
        if(mode STREQUAL "syscalls" AND TRACER_SYSCALL_TEST_LAUNCHER)
          set(_perf_test_launcher "${TRACER_SYSCALL_TEST_LAUNCHER}")
        endif()
        add_test(NAME native_repl_local_perf_${mode}
          COMMAND ${_perf_test_launcher} "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_local_perf_integration.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:repl-local-perf-target> ${mode})
        set_tests_properties(native_repl_local_perf_${mode} PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
      endforeach()
      if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        add_executable(repl-remaining-target tests/fixtures/repl_remaining.cpp)
        target_include_directories(repl-remaining-target PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_compile_options(repl-remaining-target PRIVATE -g -O0 -fno-omit-frame-pointer -fcf-protection=none)
        target_link_libraries(repl-remaining-target PRIVATE Threads::Threads)
        add_library(repl-remaining-library SHARED tests/fixtures/repl_remaining_library.cpp)
        add_test(NAME native_repl_remaining_integration
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_remaining_integration.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-remaining-target>
            $<TARGET_FILE:repl-remaining-library> $<TARGET_FILE:clang_tracer_launch_preload>)
        set_tests_properties(native_repl_remaining_integration PROPERTIES TIMEOUT 150)
        add_executable(repl-overrides-target tests/fixtures/repl_overrides.cpp)
        target_include_directories(repl-overrides-target PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_compile_options(repl-overrides-target PRIVATE -g -O0 -fno-omit-frame-pointer -fcf-protection=none)
        add_test(NAME native_repl_overrides_integration
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_overrides_integration.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:repl-overrides-target>)
        set_tests_properties(native_repl_overrides_integration PROPERTIES TIMEOUT 150)
      endif()
      add_executable(repl-browser-target tests/fixtures/repl_browser.cpp)
      target_link_libraries(repl-browser-target PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
      target_compile_options(repl-browser-target PRIVATE -g -O0 -fno-omit-frame-pointer)
      add_test(NAME native_repl_browser_integration
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_browser_integration.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:repl-browser-target> $<TARGET_FILE:call-stacks-calculator>)
      set_tests_properties(native_repl_browser_integration PROPERTIES TIMEOUT 100)
      add_library(stat-identity-shim SHARED tests/stat_identity_shim.cpp)
      target_link_libraries(stat-identity-shim PRIVATE ${CMAKE_DL_LIBS})
      # Older glibc headers inline stat/fstat at optimized call sites.
      target_compile_options(stat-identity-shim PRIVATE -O0)
      foreach(_identity_case device device_inode)
        set(_identity_env "TRACER_TEST_IDENTITY_SHIM=$<TARGET_FILE:stat-identity-shim>"
          "TRACER_TEST_REPL=$<TARGET_FILE:clang-tracer-repl>")
        if(_identity_case STREQUAL "device_inode")
          list(APPEND _identity_env "TRACER_TEST_DIFFERENT_INODE=1")
        endif()
        add_test(NAME native_repl_mapping_${_identity_case}_mismatch
          COMMAND "${CMAKE_COMMAND}" -E env ${_identity_env}
            "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_browser_integration.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/identity_mismatch_repl.sh" $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:repl-browser-target> $<TARGET_FILE:call-stacks-calculator>)
        set_tests_properties(native_repl_mapping_${_identity_case}_mismatch PROPERTIES TIMEOUT 100)
      endforeach()

      add_executable(repl-memory-target tests/fixtures/repl_memory.cpp)
      add_test(NAME native_repl_memory_integration
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_memory_integration.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:repl-memory-target>)
      set_tests_properties(native_repl_memory_integration PROPERTIES TIMEOUT 100)
      foreach(_entry_target repl-entry-target repl-entry-stripped-target)
        add_executable(${_entry_target} tests/fixtures/repl_entry.cpp)
        target_compile_options(${_entry_target} PRIVATE -g -O0 -fno-omit-frame-pointer
          -fcf-protection=none -fPIE)
        target_link_options(${_entry_target} PRIVATE -pie "LINKER:--build-id=sha1")
      endforeach()
      target_link_options(repl-entry-stripped-target PRIVATE "LINKER:--strip-all")
      add_test(NAME native_repl_entry_integration
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_entry_integration.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:repl-entry-target> $<TARGET_FILE:repl-entry-stripped-target> "${CMAKE_NM}")
      set_tests_properties(native_repl_entry_integration PROPERTIES TIMEOUT 100)
      add_test(NAME native_repl_owned_server_wait
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_owned_server_wait.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:repl-entry-target>)
      set_tests_properties(native_repl_owned_server_wait PROPERTIES TIMEOUT 100)
      add_executable(repl-object-watch-target tests/fixtures/repl_object_watch.cpp)
      set_target_properties(repl-object-watch-target PROPERTIES CXX_STANDARD 17)
      target_compile_options(repl-object-watch-target PRIVATE -g -O2 -fno-omit-frame-pointer -fcf-protection=none -fPIE)
      target_link_options(repl-object-watch-target PRIVATE -pie "LINKER:--build-id=sha1")
      target_link_libraries(repl-object-watch-target PRIVATE Threads::Threads)
      add_test(NAME native_repl_object_watch
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_watch.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-object-watch-target>
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/repl_object_watch.cpp")
      set_tests_properties(native_repl_object_watch PROPERTIES TIMEOUT 100)
      add_executable(repl-small-getter-target tests/fixtures/repl_small_getter.cpp)
      set_target_properties(repl-small-getter-target PROPERTIES CXX_STANDARD 17)
      target_compile_options(repl-small-getter-target PRIVATE -g -O2 -fno-omit-frame-pointer
        -momit-leaf-frame-pointer -fno-optimize-sibling-calls -fcf-protection=none -fno-pie)
      target_link_options(repl-small-getter-target PRIVATE -no-pie "LINKER:--build-id=sha1")
      add_test(NAME native_repl_small_getter
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_small_getter.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-small-getter-target>)
      set_tests_properties(native_repl_small_getter PROPERTIES TIMEOUT 120)
      add_executable(repl-cdtor-target tests/fixtures/repl_cdtor.cpp tests/fixtures/repl_cdtor_user.cpp
        tests/fixtures/repl_cdtor_main.cpp)
      set_target_properties(repl-cdtor-target PROPERTIES CXX_STANDARD 17)
      target_compile_options(repl-cdtor-target PRIVATE -g -O0 -fno-inline -fno-omit-frame-pointer
        -fcf-protection=none -fno-pie)
      target_link_options(repl-cdtor-target PRIVATE -no-pie "LINKER:--build-id=sha1")
      add_test(NAME native_repl_cdtor
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_cdtor.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-cdtor-target>
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/repl_cdtor.hpp"
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/repl_cdtor.cpp"
          "${CMAKE_CXX_COMPILER}")
      set_tests_properties(native_repl_cdtor PROPERTIES TIMEOUT 300)
      # Needs a GCC for the assembly transformation (skipped, exit 77, otherwise). Prefer the SDK's.
      find_program(_unnamed_receiver_gcc NAMES g++ HINTS "${TRACER_SDK_ROOT}/bin" NO_DEFAULT_PATH)
      if(NOT _unnamed_receiver_gcc)
        find_program(_unnamed_receiver_gcc NAMES g++)
      endif()
      add_test(NAME native_repl_unnamed_receiver
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_unnamed_receiver.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> "${_unnamed_receiver_gcc}")
      set_tests_properties(native_repl_unnamed_receiver PROPERTIES TIMEOUT 300
        SKIP_RETURN_CODE 77)
      # Enumerations and member pointers in DWARF-resolved signatures (issue #136), built by the
      # project compiler and, in the second test, rebuilt by the test with a GCC (skipped,
      # exit 77, without one).
      add_executable(repl-dwarf-enum-target tests/fixtures/repl_dwarf_enum.cpp)
      set_target_properties(repl-dwarf-enum-target PROPERTIES CXX_STANDARD 17)
      target_compile_options(repl-dwarf-enum-target PRIVATE -g -O0 -fno-inline -fno-omit-frame-pointer
        -fcf-protection=none -fno-pie)
      target_link_options(repl-dwarf-enum-target PRIVATE -no-pie "LINKER:--build-id=sha1")
      add_test(NAME native_repl_dwarf_enum
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_dwarf_enum.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-dwarf-enum-target>)
      set_tests_properties(native_repl_dwarf_enum PROPERTIES TIMEOUT 300)
      add_test(NAME native_repl_dwarf_enum_gcc
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_dwarf_enum.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-dwarf-enum-target>
          "${_unnamed_receiver_gcc}")
      set_tests_properties(native_repl_dwarf_enum_gcc PROPERTIES TIMEOUT 600
        SKIP_RETURN_CODE 77)
      # Unions, long double, __int128, wide enumerations, member pointers, std::nullptr_t and
      # volatile scalars in automatic capture (issue #181), on the direct and the prepared route.
      # The test builds its fixture with the project compiler and, in the second test, with a GCC
      # (skipped, exit 77, without one).
      add_test(NAME native_repl_capture_abi_values
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_capture_abi_values.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent> --compiler "${CMAKE_CXX_COMPILER}")
      set_tests_properties(native_repl_capture_abi_values PROPERTIES TIMEOUT 900)
      add_test(NAME native_repl_capture_abi_values_gcc
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_capture_abi_values.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent> --compiler "${_unnamed_receiver_gcc}"
          --require-gcc)
      set_tests_properties(native_repl_capture_abi_values_gcc PROPERTIES TIMEOUT 900
        SKIP_RETURN_CODE 77)
      # Wide strings and views (issue #177) in automatic capture, on the direct and the prepared
      # route. The test builds its fixture with the project compiler and, in the second test, with a
      # GCC (skipped, exit 77, without one).
      add_test(NAME native_repl_capture_wide_strings
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_capture_wide_strings.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent> --compiler "${CMAKE_CXX_COMPILER}")
      set_tests_properties(native_repl_capture_wide_strings PROPERTIES TIMEOUT 900)
      add_test(NAME native_repl_capture_wide_strings_gcc
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_capture_wide_strings.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent> --compiler "${_unnamed_receiver_gcc}"
          --require-gcc)
      set_tests_properties(native_repl_capture_wide_strings_gcc PROPERTIES TIMEOUT 900
        SKIP_RETURN_CODE 77)
      # Multimap, multiset, forward_list, the container adaptors and valarray (issue #175) in
      # automatic capture, on the direct and the prepared route. The test builds its fixture with
      # the project compiler and, in the second test, with a GCC (skipped, exit 77, without one).
      add_test(NAME native_repl_capture_containers
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_capture_containers.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent> --compiler "${CMAKE_CXX_COMPILER}")
      set_tests_properties(native_repl_capture_containers PROPERTIES TIMEOUT 900)
      add_test(NAME native_repl_capture_containers_gcc
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_capture_containers.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent> --compiler "${_unnamed_receiver_gcc}"
          --require-gcc)
      set_tests_properties(native_repl_capture_containers_gcc PROPERTIES TIMEOUT 900
        SKIP_RETURN_CODE 77)
      # Maps keyed by a record, a floating-point number, an optional, a container, a wide string
      # (issue #173), on both routes, in the project compiler and, in the second test, a GCC
      # (skipped, exit 77, without one).
      add_test(NAME native_repl_capture_map_keys
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_capture_map_keys.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent> --compiler "${CMAKE_CXX_COMPILER}")
      set_tests_properties(native_repl_capture_map_keys PROPERTIES TIMEOUT 900)
      add_test(NAME native_repl_capture_map_keys_gcc
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_capture_map_keys.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent> --compiler "${_unnamed_receiver_gcc}"
          --require-gcc)
      set_tests_properties(native_repl_capture_map_keys_gcc PROPERTIES TIMEOUT 900
        SKIP_RETURN_CODE 77)
      # Records with 127 to 5000 fields, long field names and deep nesting (issue #172): no
      # limit on the number of fields, and the limits that remain are options that say which one
      # to raise. Both routes, in the project compiler and, in the second test, a GCC (skipped,
      # exit 77, without one).
      add_test(NAME native_repl_capture_wide_records
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_capture_wide_records.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent> --compiler "${CMAKE_CXX_COMPILER}")
      set_tests_properties(native_repl_capture_wide_records PROPERTIES TIMEOUT 900)
      add_test(NAME native_repl_capture_wide_records_gcc
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_capture_wide_records.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent> --compiler "${_unnamed_receiver_gcc}"
          --require-gcc)
      set_tests_properties(native_repl_capture_wide_records_gcc PROPERTIES TIMEOUT 900
        SKIP_RETURN_CODE 77)
      # Records that hold a base more than once (issue #179): one probed function, on the direct
      # and the prepared route, in the project compiler and, in the second test, a GCC (skipped,
      # exit 77, without one).
      add_test(NAME native_repl_repeated_bases
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_repeated_bases.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent> --compiler "${CMAKE_CXX_COMPILER}")
      set_tests_properties(native_repl_repeated_bases PROPERTIES TIMEOUT 600)
      add_test(NAME native_repl_repeated_bases_gcc
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_repeated_bases.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent> --compiler "${_unnamed_receiver_gcc}"
          --require-gcc)
      set_tests_properties(native_repl_repeated_bases_gcc PROPERTIES TIMEOUT 600
        SKIP_RETURN_CODE 77)
      # Value types of the standard library in automatic capture (issue #176): chrono, complex,
      # bitset, atomic, reference_wrapper, function, error_code, exception_ptr, thread::id,
      # filesystem::path and std::any, on the direct and the prepared route. The test builds its
      # fixture with the project compiler and, in the second test, with a GCC (skipped, exit 77,
      # without one).
      add_test(NAME native_repl_capture_std_values
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_capture_std_values.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent> --compiler "${CMAKE_CXX_COMPILER}")
      set_tests_properties(native_repl_capture_std_values PROPERTIES TIMEOUT 900)
      add_test(NAME native_repl_capture_std_values_gcc
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_capture_std_values.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent> --compiler "${_unnamed_receiver_gcc}"
          --require-gcc)
      set_tests_properties(native_repl_capture_std_values_gcc PROPERTIES TIMEOUT 900
        SKIP_RETURN_CODE 77)
      # Standard containers and std::unique_ptr with a comparator, hash, equality, allocator or
      # deleter that is not the library default (issue #174), on the direct and the prepared
      # route, with the diagnostics for what is refused. The test builds its fixture with the
      # project compiler and, in the second test, with a GCC (skipped, exit 77, without one).
      add_test(NAME native_repl_capture_policies
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_capture_policies.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent> --compiler "${CMAKE_CXX_COMPILER}")
      set_tests_properties(native_repl_capture_policies PROPERTIES TIMEOUT 900)
      add_test(NAME native_repl_capture_policies_gcc
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_capture_policies.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent> --compiler "${_unnamed_receiver_gcc}"
          --require-gcc)
      set_tests_properties(native_repl_capture_policies_gcc PROPERTIES TIMEOUT 900
        SKIP_RETURN_CODE 77)
      # The direct and the prepared capture route decode the same records to the same values, and
      # a header that lays a record out differently from the target is not read (issue #178).
      add_test(NAME native_repl_capture_route_parity
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_route_parity.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent> --compiler "${CMAKE_CXX_COMPILER}")
      set_tests_properties(native_repl_capture_route_parity PROPERTIES TIMEOUT 900)
      add_test(NAME native_repl_capture_route_parity_gcc
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_route_parity.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent> --compiler "${_unnamed_receiver_gcc}"
          --require-gcc)
      set_tests_properties(native_repl_capture_route_parity_gcc PROPERTIES TIMEOUT 900
        SKIP_RETURN_CODE 77)
      # Narrow and unsigned 32-bit integers in DWARF-resolved signatures (issue #145), built by the
      # project compiler and, in the second test, rebuilt by the test with a GCC (skipped, exit 77,
      # without one).
      add_executable(repl-dwarf-narrow-target tests/fixtures/repl_dwarf_narrow.cpp)
      set_target_properties(repl-dwarf-narrow-target PROPERTIES CXX_STANDARD 17)
      target_compile_options(repl-dwarf-narrow-target PRIVATE -g -O0 -fno-inline -fno-omit-frame-pointer
        -fcf-protection=none -fno-pie)
      target_link_options(repl-dwarf-narrow-target PRIVATE -no-pie "LINKER:--build-id=sha1")
      add_test(NAME native_repl_dwarf_narrow
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_dwarf_narrow.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-dwarf-narrow-target>)
      set_tests_properties(native_repl_dwarf_narrow PROPERTIES TIMEOUT 300)
      add_test(NAME native_repl_dwarf_narrow_gcc
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_dwarf_narrow.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-dwarf-narrow-target>
          "${_unnamed_receiver_gcc}")
      set_tests_properties(native_repl_dwarf_narrow_gcc PROPERTIES TIMEOUT 300
        SKIP_RETURN_CODE 77)
      # Receiver layouts that headerless DWARF callbacks rebuild (issue #146): bases, bit-fields,
      # record, union, array and anonymous members and declared alignment. The second test rebuilds
      # the fixture with a GCC (skipped, exit 77, without one).
      add_executable(repl-dwarf-layout-target tests/fixtures/repl_dwarf_layout.cpp)
      set_target_properties(repl-dwarf-layout-target PROPERTIES CXX_STANDARD 17)
      target_compile_options(repl-dwarf-layout-target PRIVATE -g -O0 -fno-inline -fno-omit-frame-pointer
        -fcf-protection=none -fno-pie)
      target_link_options(repl-dwarf-layout-target PRIVATE -no-pie "LINKER:--build-id=sha1")
      add_test(NAME native_repl_dwarf_layout
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_dwarf_layout.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-dwarf-layout-target>)
      set_tests_properties(native_repl_dwarf_layout PROPERTIES TIMEOUT 600)
      add_test(NAME native_repl_dwarf_layout_gcc
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_dwarf_layout.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-dwarf-layout-target>
          "${_unnamed_receiver_gcc}")
      set_tests_properties(native_repl_dwarf_layout_gcc PROPERTIES TIMEOUT 600
        SKIP_RETURN_CODE 77)
      add_executable(repl-virtual-target tests/fixtures/repl_virtual.cpp
        tests/fixtures/repl_virtual_main.cpp)
      set_target_properties(repl-virtual-target PROPERTIES CXX_STANDARD 17)
      target_compile_options(repl-virtual-target PRIVATE -g -O0 -fno-inline -fno-omit-frame-pointer
        -fcf-protection=none -fno-pie)
      target_link_options(repl-virtual-target PRIVATE -no-pie "LINKER:--build-id=sha1")
      add_test(NAME native_repl_virtual
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_virtual.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-virtual-target>
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/repl_virtual.hpp"
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/repl_virtual.cpp"
          "${CMAKE_CXX_COMPILER}")
      set_tests_properties(native_repl_virtual PROPERTIES TIMEOUT 600)
      # The same scenarios on a GCC-built fixture (skipped, exit 77, without a GCC): GCC describes
      # pure methods, destructor declarations and split bodies differently from Clang.
      add_test(NAME native_repl_virtual_gcc
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_virtual.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-virtual-target>
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/repl_virtual.hpp"
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/repl_virtual.cpp"
          "${CMAKE_CXX_COMPILER}" "${_unnamed_receiver_gcc}")
      set_tests_properties(native_repl_virtual_gcc PROPERTIES TIMEOUT 600 SKIP_RETURN_CODE 77)
      # Standard-library records resolve their real headers; the fixture is also rebuilt by the
      # test with a GCC (the SDK's when there is one) in both libstdc++ string ABIs.
      add_executable(repl-std-headers-target tests/fixtures/repl_std_headers.cpp
        tests/fixtures/repl_std_headers_main.cpp)
      set_target_properties(repl-std-headers-target PROPERTIES CXX_STANDARD 17)
      target_compile_options(repl-std-headers-target PRIVATE -g -O0 -fno-inline
        -fno-omit-frame-pointer -fcf-protection=none -fno-pie)
      target_link_options(repl-std-headers-target PRIVATE -no-pie "LINKER:--build-id=sha1")
      find_program(_std_headers_gxx NAMES g++ HINTS "${TRACER_SDK_ROOT}/bin" NO_DEFAULT_PATH)
      if(NOT _std_headers_gxx)
        find_program(_std_headers_gxx NAMES g++)
      endif()
      if(NOT _std_headers_gxx)
        set(_std_headers_gxx "${CMAKE_CXX_COMPILER}")
      endif()
      set(_std_headers_link_flags "-")
      if(TRACER_SDK_ROOT AND TRACER_DYNAMIC_LOADER)
        set(_std_headers_link_flags
          "-Wl,--dynamic-linker=${TRACER_DYNAMIC_LOADER} -Wl,--enable-new-dtags -Wl,-rpath,${TRACER_SDK_ROOT}/x86_64-1a-linux-gnu/lib64:${CMAKE_SYSROOT}/lib64")
      endif()
      find_program(_std_headers_dwarfdump NAMES llvm-dwarfdump
        HINTS "${TRACER_SDK_ROOT}/bin" "${LLVM_TOOLS_BINARY_DIR}")
      if(NOT _std_headers_dwarfdump)
        set(_std_headers_dwarfdump "-")
      endif()
      add_test(NAME native_repl_std_headers
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_std_headers.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-std-headers-target>
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures" "${_std_headers_gxx}"
          "${_std_headers_link_flags}" "${_std_headers_dwarfdump}")
      # Exit 77: no llvm-dwarfdump, so the comparison with the DWARF template tags did not run.
      set_tests_properties(native_repl_std_headers PROPERTIES TIMEOUT 1500 SKIP_RETURN_CODE 77)
      # A value that automatic capture cannot encode must not keep a probe from installing; the
      # fixture is rebuilt by the test with the GCC of the SDK when there is one.
      add_executable(repl-capture-install-target tests/fixtures/repl_capture_install.cpp
        tests/fixtures/repl_capture_install_main.cpp)
      set_target_properties(repl-capture-install-target PROPERTIES CXX_STANDARD 17)
      target_compile_options(repl-capture-install-target PRIVATE -g -O0 -fno-inline
        -fno-omit-frame-pointer -fcf-protection=none -fno-pie)
      target_link_options(repl-capture-install-target PRIVATE -no-pie "LINKER:--build-id=sha1")
      add_test(NAME native_repl_capture_install
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_capture_install.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-capture-install-target>
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures" "${_std_headers_gxx}"
          "${_std_headers_link_flags}")
      set_tests_properties(native_repl_capture_install PROPERTIES TIMEOUT 900)
      add_executable(repl-variadic-target tests/fixtures/repl_variadic.cpp)
      set_target_properties(repl-variadic-target PROPERTIES CXX_STANDARD 17)
      target_compile_options(repl-variadic-target PRIVATE -g -O0 -fno-inline -fno-omit-frame-pointer
        -fcf-protection=none -fno-pie)
      target_link_options(repl-variadic-target PRIVATE -no-pie "LINKER:--build-id=sha1")
      add_test(NAME native_repl_variadic
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_variadic.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-variadic-target>)
      set_tests_properties(native_repl_variadic PROPERTIES TIMEOUT 300)
      set(_anon_fixtures "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/anon_pointer")
      add_library(repl-anon-library-one SHARED "${_anon_fixtures}/anon_library_one.cpp")
      add_library(repl-anon-library-two SHARED "${_anon_fixtures}/anon_library_two.cpp")
      set_target_properties(repl-anon-library-one PROPERTIES OUTPUT_NAME anon_one CXX_STANDARD 17)
      set_target_properties(repl-anon-library-two PROPERTIES OUTPUT_NAME anon_two CXX_STANDARD 17)
      foreach(_anon_library repl-anon-library-one repl-anon-library-two)
        target_compile_options(${_anon_library} PRIVATE -g -O0 -fno-inline -fcf-protection=none)
        target_link_options(${_anon_library} PRIVATE "LINKER:--build-id=sha1")
      endforeach()
      add_executable(repl-anon-pointer-target
        "${_anon_fixtures}/anon_unit_a.cpp" "${_anon_fixtures}/anon_unit_b.cpp"
        "${_anon_fixtures}/anon_local.cpp" "${_anon_fixtures}/anon_main.cpp")
      set_target_properties(repl-anon-pointer-target PROPERTIES CXX_STANDARD 17)
      target_compile_options(repl-anon-pointer-target PRIVATE -g -O0 -fno-inline
        -fno-omit-frame-pointer -fcf-protection=none -fno-pie)
      target_link_options(repl-anon-pointer-target PRIVATE -no-pie "LINKER:--build-id=sha1")
      target_link_libraries(repl-anon-pointer-target PRIVATE repl-anon-library-one repl-anon-library-two)
      add_test(NAME native_repl_anon_pointer
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_anon_pointer.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-anon-pointer-target>)
      set_tests_properties(native_repl_anon_pointer PROPERTIES TIMEOUT 300)
      add_executable(repl-person-target tests/fixtures/person/person.cpp tests/fixtures/person/driver.cpp)
      set_target_properties(repl-person-target PROPERTIES CXX_STANDARD 17 INTERPROCEDURAL_OPTIMIZATION OFF)
      target_compile_options(repl-person-target PRIVATE -g -O2 -fno-omit-frame-pointer -fcf-protection=none -fno-pie)
      target_link_options(repl-person-target PRIVATE -no-pie "LINKER:--build-id=sha1")
      add_test(NAME native_repl_person_store
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_person_store.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-person-target>
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/person/person.cpp")
      set_tests_properties(native_repl_person_store PROPERTIES TIMEOUT 100)
      foreach(_record_variant repl-object-plan-target repl-object-plan-rebuilt-target repl-object-union-target)
        add_executable(${_record_variant}
          tests/fixtures/object_plan/record.cpp tests/fixtures/object_plan/driver.cpp)
        set_target_properties(${_record_variant} PROPERTIES
          CXX_STANDARD 17 INTERPROCEDURAL_OPTIMIZATION OFF)
        target_compile_options(${_record_variant} PRIVATE
          -g -O2 -fPIE -fno-optimize-sibling-calls -fcf-protection=none)
        target_link_options(${_record_variant} PRIVATE -pie "LINKER:--build-id=sha1")
        target_link_libraries(${_record_variant} PRIVATE Threads::Threads)
      endforeach()
      target_compile_definitions(repl-object-plan-rebuilt-target PRIVATE OBJECT_PLAN_PADDED)
      target_compile_definitions(repl-object-union-target PRIVATE OBJECT_PLAN_UNION)
      add_test(NAME native_repl_object_plan
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_plan.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-object-plan-target>
          $<TARGET_FILE:repl-object-plan-rebuilt-target>)
      set_tests_properties(native_repl_object_plan PROPERTIES TIMEOUT 120)
      foreach(_template_backend IN ITEMS ptrace code-cache)
        add_test(NAME native_repl_object_template_${_template_backend}
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_template.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:object-watch-template-fixture>
            --backend ${_template_backend})
        set_tests_properties(native_repl_object_template_${_template_backend} PROPERTIES TIMEOUT 180)
      endforeach()
      add_test(NAME native_repl_object_union
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_union.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-object-union-target>)
      set_tests_properties(native_repl_object_union PROPERTIES TIMEOUT 120)
      add_executable(repl-object-lifetime-target tests/fixtures/object_lifetime/fixture.cpp)
      set_target_properties(repl-object-lifetime-target PROPERTIES
        CXX_STANDARD 17 INTERPROCEDURAL_OPTIMIZATION OFF)
      target_compile_options(repl-object-lifetime-target PRIVATE
        -g -O0 -fno-omit-frame-pointer -fPIE -fcf-protection=none)
      target_link_options(repl-object-lifetime-target PRIVATE -pie "LINKER:--build-id=sha1")
      add_test(NAME native_repl_object_lifetime
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_lifetime.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-object-lifetime-target> --check-reuse)
      set_tests_properties(native_repl_object_lifetime PROPERTIES TIMEOUT 120)
      add_test(NAME native_repl_object_lifetime_native
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_lifetime.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-object-lifetime-target> --check-reuse --backend code-cache)
      set_tests_properties(native_repl_object_lifetime_native PROPERTIES TIMEOUT 120)
      foreach(_optimization O0 O2)
        set(_unpadded_target repl-object-unpadded-${_optimization}-target)
        add_executable(${_unpadded_target} tests/fixtures/object_lifetime/unpadded.cpp
          tests/fixtures/object_lifetime/unpadded_main.cpp)
        set_target_properties(${_unpadded_target} PROPERTIES
          CXX_STANDARD 17 INTERPROCEDURAL_OPTIMIZATION OFF)
        target_compile_options(${_unpadded_target} PRIVATE -g -${_optimization} -fno-inline
          -falign-functions=16 -fno-omit-frame-pointer -fPIE -fcf-protection=none)
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
          target_compile_options(${_unpadded_target} PRIVATE -fstandalone-debug)
        endif()
        target_link_options(${_unpadded_target} PRIVATE -pie "LINKER:--build-id=sha1")
        if(_optimization STREQUAL "O0")
          set(_unpadded_cases vi)
        else()
          set(_unpadded_cases vd)
        endif()
        foreach(_backend ptrace code-cache)
          set(_cases ${_unpadded_cases})
          if(_optimization STREQUAL "O2" AND _backend STREQUAL "ptrace")
            string(APPEND _cases c)
          endif()
          set(_test native_repl_object_unpadded_${_optimization}_${_backend})
          add_test(NAME ${_test}
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_unpadded.py"
              $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
              $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:${_unpadded_target}>
              ${_cases} --backend ${_backend})
          set_tests_properties(${_test} PROPERTIES TIMEOUT 120)
        endforeach()
      endforeach()
      add_test(NAME native_repl_object_lifetime_tail_callers
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_unpadded.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-object-unpadded-O2-target>
          xy --backend code-cache --rejection "unverified tail caller")
      set_tests_properties(native_repl_object_lifetime_tail_callers PROPERTIES TIMEOUT 120)
      add_test(NAME native_repl_object_hidden_writer_call
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_unpadded.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-object-unpadded-O2-target>
          h --backend code-cache --rejection "cannot verify a potential code-cache call or branch")
      set_tests_properties(native_repl_object_hidden_writer_call PROPERTIES TIMEOUT 120)
      foreach(_optimization O0 O2)
        set(_string_target repl-object-string-lifetime-${_optimization}-target)
        add_executable(${_string_target} tests/fixtures/object_lifetime/unpadded.cpp
          tests/fixtures/object_lifetime/unpadded_main.cpp)
        set_target_properties(${_string_target} PROPERTIES CXX_STANDARD 17 INTERPROCEDURAL_OPTIMIZATION OFF)
        target_compile_options(${_string_target} PRIVATE -g -${_optimization} -falign-functions=1
          -fno-sized-deallocation -fPIE -fcf-protection=none)
        target_link_options(${_string_target} PRIVATE -pie "LINKER:--build-id=sha1")
        add_test(NAME native_repl_object_string_lifetime_${_optimization}
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_unpadded.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:${_string_target}> tp --backend code-cache)
        set_tests_properties(native_repl_object_string_lifetime_${_optimization} PROPERTIES TIMEOUT 120)
      endforeach()
      add_executable(repl-object-follow-lifetime-target tests/fixtures/object_lifetime/follow_main.cpp
        tests/fixtures/object_lifetime/follow_order.cpp)
      set_target_properties(repl-object-follow-lifetime-target PROPERTIES
        CXX_STANDARD 17 INTERPROCEDURAL_OPTIMIZATION OFF)
      target_compile_options(repl-object-follow-lifetime-target PRIVATE -g -O2 -fPIE -fcf-protection=none)
      target_link_options(repl-object-follow-lifetime-target PRIVATE -pie "LINKER:--build-id=sha1")
      add_test(NAME native_repl_object_follow_lifetime
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_follow_lifetime.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-object-follow-lifetime-target>)
      set_tests_properties(native_repl_object_follow_lifetime PROPERTIES TIMEOUT 120)
      foreach(_indirect_target repl-object-indirect-target repl-object-multi-indirect-target)
        add_executable(${_indirect_target}
          tests/fixtures/object_plan/record.cpp tests/fixtures/object_plan/indirect.cpp)
        set_target_properties(${_indirect_target} PROPERTIES
          CXX_STANDARD 17 INTERPROCEDURAL_OPTIMIZATION OFF)
        target_compile_options(${_indirect_target} PRIVATE
          -g -O2 -fPIE -fomit-frame-pointer -fno-optimize-sibling-calls -fcf-protection=none)
        target_link_options(${_indirect_target} PRIVATE -pie "LINKER:--build-id=sha1")
      endforeach()
      target_compile_definitions(repl-object-multi-indirect-target PRIVATE TRACE_TEST_MULTI_INDIRECT)
      add_test(NAME native_repl_object_indirect
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_indirect.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-object-indirect-target>)
      set_tests_properties(native_repl_object_indirect PROPERTIES TIMEOUT 120)
      add_test(NAME native_repl_object_multi_indirect
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_indirect.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-object-multi-indirect-target>
          --entry-multi)
      set_tests_properties(native_repl_object_multi_indirect PROPERTIES TIMEOUT 120)
      add_executable(repl-object-origin-target tests/fixtures/object_origin/main.cpp
        tests/fixtures/object_origin/record.cpp tests/fixtures/object_origin/opaque.cpp)
      set_target_properties(repl-object-origin-target PROPERTIES
        CXX_STANDARD 17 INTERPROCEDURAL_OPTIMIZATION OFF)
      target_compile_options(repl-object-origin-target PRIVATE
        -g -O2 -fPIE -fno-optimize-sibling-calls -fcf-protection=none)
      target_link_options(repl-object-origin-target PRIVATE -pie "LINKER:--build-id=sha1")
      set_source_files_properties(tests/fixtures/object_origin/opaque.cpp
        PROPERTIES COMPILE_OPTIONS "-g0")
      add_test(NAME native_repl_object_origin
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_origin.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-object-origin-target> --limits)
      set_tests_properties(native_repl_object_origin PROPERTIES TIMEOUT 120)
      add_test(NAME native_repl_code_cache_faults
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_person_store.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-person-target>
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/person/person.cpp" --backend code-cache --faults)
      set_tests_properties(native_repl_code_cache_faults PROPERTIES TIMEOUT 120)
      add_test(NAME native_repl_code_cache_entry_faults
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_person_store.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-person-target>
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/person/person.cpp" --backend code-cache --entry-faults)
      set_tests_properties(native_repl_code_cache_entry_faults PROPERTIES TIMEOUT 120)
      add_library(repl-shared-shapes-library SHARED tests/fixtures/shared_shapes/library.cpp)
      add_executable(repl-shared-shapes-target tests/fixtures/shared_shapes/driver.cpp)
      set_target_properties(repl-shared-shapes-library repl-shared-shapes-target
        PROPERTIES CXX_STANDARD 17 INTERPROCEDURAL_OPTIMIZATION OFF)
      tracer_gcc8_patchable_fixture(repl-shared-shapes-library)
      target_compile_options(repl-shared-shapes-library PRIVATE
        -g -O2 -fno-optimize-sibling-calls -fcf-protection=none)
      target_compile_options(repl-shared-shapes-target PRIVATE
        -g -O2 -fno-pie -fno-optimize-sibling-calls -fcf-protection=none)
      target_link_options(repl-shared-shapes-library PRIVATE "LINKER:--build-id=sha1")
      target_link_options(repl-shared-shapes-target PRIVATE -no-pie "LINKER:--build-id=sha1")
      target_link_libraries(repl-shared-shapes-target PRIVATE ${CMAKE_DL_LIBS})
      add_test(NAME native_repl_code_cache_shared
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_shared_object_cache.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-shared-shapes-target>
          $<TARGET_FILE:repl-shared-shapes-library>)
      set_tests_properties(native_repl_code_cache_shared PROPERTIES TIMEOUT 120)
      if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
        find_program(TRACER_LLVM_DWARFDUMP NAMES llvm-dwarfdump llvm-dwarfdump-${LLVM_VERSION_MAJOR}
          HINTS "${LLVM_TOOLS_BINARY_DIR}" REQUIRED)
        add_test(NAME native_repl_type_object_probe
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_type_object_probe.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:clang_tracer_agent> "${CMAKE_CXX_COMPILER}"
            --dwarfdump "${TRACER_LLVM_DWARFDUMP}")
        set_tests_properties(native_repl_type_object_probe PROPERTIES TIMEOUT 180)
        add_library(repl-object-shared-writer-library SHARED
          tests/fixtures/object_shared_writer/library.cpp)
        add_executable(repl-object-shared-writer-target
          tests/fixtures/object_shared_writer/main.cpp)
        add_executable(repl-object-shared-writer-interposed-target
          tests/fixtures/object_shared_writer/main.cpp)
        target_compile_definitions(repl-object-shared-writer-interposed-target PRIVATE
          SHARED_WRITER_INTERPOSE=1)
        add_executable(repl-object-shared-writer-weak-target
          tests/fixtures/object_shared_writer/main.cpp)
        target_compile_definitions(repl-object-shared-writer-weak-target PRIVATE
          SHARED_WRITER_WEAK_INTERPOSE=1)
        set_target_properties(repl-object-shared-writer-library repl-object-shared-writer-target
          PROPERTIES CXX_STANDARD 17 INTERPROCEDURAL_OPTIMIZATION OFF)
        set_target_properties(repl-object-shared-writer-interposed-target
          PROPERTIES CXX_STANDARD 17 INTERPROCEDURAL_OPTIMIZATION OFF)
        set_target_properties(repl-object-shared-writer-weak-target
          PROPERTIES CXX_STANDARD 17 INTERPROCEDURAL_OPTIMIZATION OFF)
        target_include_directories(repl-object-shared-writer-library PRIVATE
          tests/fixtures/object_shared_writer)
        target_include_directories(repl-object-shared-writer-target PRIVATE
          tests/fixtures/object_shared_writer)
        tracer_gcc8_patchable_fixture(repl-object-shared-writer-library)
        target_compile_options(repl-object-shared-writer-library PRIVATE
          -g -O1 -fPIC -fsemantic-interposition -fno-inline -fno-optimize-sibling-calls
          -fpatchable-function-entry=5,0)
        target_compile_options(repl-object-shared-writer-target PRIVATE -g -O0 -fPIE)
        target_compile_options(repl-object-shared-writer-interposed-target PRIVATE
          -g -O1 -fPIE)
        target_compile_options(repl-object-shared-writer-weak-target PRIVATE
          -g -O1 -fPIE -fno-optimize-sibling-calls)
        target_link_options(repl-object-shared-writer-library PRIVATE
          "LINKER:--build-id=sha1" "LINKER:-z,lazy")
        target_link_options(repl-object-shared-writer-target PRIVATE
          -pie "LINKER:--build-id=sha1" "LINKER:-z,lazy")
        target_link_options(repl-object-shared-writer-interposed-target PRIVATE
          -pie -rdynamic "LINKER:--build-id=sha1" "LINKER:-z,lazy")
        target_link_options(repl-object-shared-writer-weak-target PRIVATE
          -pie -rdynamic "LINKER:--build-id=sha1" "LINKER:-z,lazy")
        target_link_libraries(repl-object-shared-writer-target PRIVATE repl-object-shared-writer-library)
        target_link_libraries(repl-object-shared-writer-interposed-target PRIVATE
          repl-object-shared-writer-library)
        target_link_libraries(repl-object-shared-writer-weak-target PRIVATE
          repl-object-shared-writer-library)
        add_test(NAME native_repl_object_shared_writer_plt
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_shared_writer.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:${_object_cache_agent}> $<TARGET_FILE:repl-object-shared-writer-target>
            $<TARGET_FILE:repl-object-shared-writer-library> "${CMAKE_OBJDUMP}" "${CMAKE_NM}"
            --scenario lazy)
        set_tests_properties(native_repl_object_shared_writer_plt PROPERTIES TIMEOUT 180)
        add_test(NAME native_repl_object_shared_writer_plt_eager
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_shared_writer.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:${_object_cache_agent}> $<TARGET_FILE:repl-object-shared-writer-target>
            $<TARGET_FILE:repl-object-shared-writer-library> "${CMAKE_OBJDUMP}" "${CMAKE_NM}"
            --scenario eager)
        set_tests_properties(native_repl_object_shared_writer_plt_eager PROPERTIES TIMEOUT 180)
        add_test(NAME native_repl_object_shared_writer_plt_interposed
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_shared_writer.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:${_object_cache_agent}> $<TARGET_FILE:repl-object-shared-writer-interposed-target>
            $<TARGET_FILE:repl-object-shared-writer-library> "${CMAKE_OBJDUMP}" "${CMAKE_NM}"
            --scenario interposed)
        set_tests_properties(native_repl_object_shared_writer_plt_interposed PROPERTIES TIMEOUT 180)
        add_test(NAME native_repl_object_shared_writer_plt_weak_export
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_object_shared_writer.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:${_object_cache_agent}> $<TARGET_FILE:repl-object-shared-writer-weak-target>
            $<TARGET_FILE:repl-object-shared-writer-library> "${CMAKE_OBJDUMP}" "${CMAKE_NM}"
            --scenario weak)
        set_tests_properties(native_repl_object_shared_writer_plt_weak_export PROPERTIES TIMEOUT 180)
      endif()
      add_executable(repl-atomic-person-target
        tests/fixtures/atomic_person/operations.cpp tests/fixtures/atomic_person/driver.cpp)
      set_target_properties(repl-atomic-person-target PROPERTIES CXX_STANDARD 17 INTERPROCEDURAL_OPTIMIZATION OFF)
      target_compile_options(repl-atomic-person-target PRIVATE -g -O2 -fno-omit-frame-pointer -fcf-protection=none -fno-pie)
      target_link_options(repl-atomic-person-target PRIVATE -no-pie "LINKER:--build-id=sha1")
      target_link_libraries(repl-atomic-person-target PRIVATE Threads::Threads)
      add_test(NAME native_repl_atomic_store
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_atomic_store.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-atomic-person-target>)
      set_tests_properties(native_repl_atomic_store PROPERTIES TIMEOUT 120)
      add_test(NAME native_repl_atomic_live_detach
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_atomic_store.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-atomic-person-target>
          --detach --iterations 1000 --trials 2)
      set_tests_properties(native_repl_atomic_live_detach PROPERTIES TIMEOUT 120)
      add_test(NAME native_repl_code_cache_atomic
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_atomic_store.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-atomic-person-target>
          --backend code-cache)
      add_test(NAME native_repl_code_cache_live_detach
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_atomic_store.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-atomic-person-target>
          --backend code-cache --detach --iterations 1000 --trials 2)
      set_tests_properties(native_repl_code_cache_atomic native_repl_code_cache_live_detach
        PROPERTIES TIMEOUT 120)
      add_executable(repl-reload-target tests/fixtures/repl_reload.cpp)
      target_include_directories(repl-reload-target PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
      target_compile_options(repl-reload-target PRIVATE -g -O0 -fno-omit-frame-pointer -fcf-protection=none)
      target_link_libraries(repl-reload-target PRIVATE Threads::Threads)
      add_test(NAME native_repl_reload_integration
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_reload_integration.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:repl-reload-target>)
      set_tests_properties(native_repl_reload_integration PROPERTIES TIMEOUT 240)
      add_test(NAME native_repl_agent_plugins
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_agent_plugins.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-reload-target>
          "${CMAKE_CURRENT_SOURCE_DIR}/examples/jit-plugin-globals")
      set_tests_properties(native_repl_agent_plugins PROPERTIES TIMEOUT 120)
      add_test(NAME native_repl_agent_plugin_fallback
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_agent_plugins.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-reload-target>
          "${CMAKE_CURRENT_SOURCE_DIR}/examples/jit-plugin-globals" fallback)
      set_tests_properties(native_repl_agent_plugin_fallback PROPERTIES TIMEOUT 120)
      add_test(NAME native_repl_agent_plugin_autoload
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_agent_plugins.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-reload-target>
          "${CMAKE_CURRENT_SOURCE_DIR}/examples/jit-plugin-globals" autoload)
      set_tests_properties(native_repl_agent_plugin_autoload PROPERTIES TIMEOUT 120)
      add_test(NAME native_repl_agent_observer
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_agent_observer.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-reload-target>
          "${CMAKE_CURRENT_SOURCE_DIR}/examples/repl-agent-observer")
      set_tests_properties(native_repl_agent_observer PROPERTIES TIMEOUT 120)
      if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        add_test(NAME native_repl_fixed_limits
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_fixed_limits.py"
            $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
            $<TARGET_FILE:repl-reload-target>)
        set_tests_properties(native_repl_fixed_limits PROPERTIES TIMEOUT 600)
      endif()
      add_test(NAME native_repl_many_probes
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_many_probes.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:repl-reload-target>)
      set_tests_properties(native_repl_many_probes PROPERTIES TIMEOUT 600)
      add_executable(repl-bulk-concrete-target
        examples/prepared-injectors/concrete/target.cpp
        examples/prepared-injectors/concrete/virtual.cpp)
      target_compile_options(repl-bulk-concrete-target PRIVATE -g -O0 -fno-omit-frame-pointer -fcf-protection=none)
      add_test(NAME native_repl_bulk_preview
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_bulk_preview.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/cpp_name_fixture.cpp" $<TARGET_FILE:repl-bulk-concrete-target>
          $<TARGET_FILE:repl-browser-target> $<TARGET_FILE:call-stacks-calculator>
          "${CMAKE_CXX_COMPILER}")
      set_tests_properties(native_repl_bulk_preview PROPERTIES TIMEOUT 120)
      add_test(NAME native_repl_bulk_apply
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_bulk_apply.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:cpp-name-fixture>)
      set_tests_properties(native_repl_bulk_apply PROPERTIES TIMEOUT 120)
      add_test(NAME native_repl_prepared_integration
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_prepared_integration.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent>
          --target $<TARGET_FILE:prepared-injectors-target>
          --changed-target $<TARGET_FILE:prepared-injectors-changed-target>
          --example "${CMAKE_CURRENT_SOURCE_DIR}/examples/prepared-injectors"
          --compdb "${CMAKE_CURRENT_BINARY_DIR}/compile_commands.json"
          --compiler "${CMAKE_CXX_COMPILER}")
      set_tests_properties(native_repl_prepared_integration PROPERTIES TIMEOUT 240)
      add_test(NAME native_repl_prepared_factory_library
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_prepared_factory_library.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent>
          --preparer $<TARGET_FILE:clang-tracer-prepare-injectors-native>
          --compiler "${CMAKE_CXX_COMPILER}")
      set_tests_properties(native_repl_prepared_factory_library PROPERTIES TIMEOUT 180)
      add_test(NAME native_repl_prepared_handle_return
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_prepared_handle_return.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent>
          --preparer $<TARGET_FILE:clang-tracer-prepare-injectors-native>
          --compiler "${CMAKE_CXX_COMPILER}"
          --example "${CMAKE_CURRENT_SOURCE_DIR}/examples/prepared-injectors/handle")
      # This runs 52 capture scenarios, including their collection waits and
      # fixture builds; the complete matrix exceeds 15 minutes on the GCC 8 SDK.
      set_tests_properties(native_repl_prepared_handle_return PROPERTIES TIMEOUT 1800)
      foreach(_templates_target repl-headerless-templates-target repl-elf-signature-target)
        add_executable(${_templates_target} tests/fixtures/repl_headerless_templates.cpp)
        target_compile_options(${_templates_target} PRIVATE -g -O0
          -fno-omit-frame-pointer -fcf-protection=none)
      endforeach()
      target_link_options(repl-elf-signature-target PRIVATE "LINKER:--strip-debug")
      add_test(NAME native_repl_headerless_templates
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_headerless_templates.sh"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-headerless-templates-target>)
      set_tests_properties(native_repl_headerless_templates PROPERTIES TIMEOUT 180)
      add_test(NAME native_repl_elf_signature
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_elf_signature.sh"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-elf-signature-target>)
      set_tests_properties(native_repl_elf_signature PROPERTIES TIMEOUT 180)
      add_test(NAME native_repl_prepared_concrete
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_prepared_concrete.sh"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:prepared-concrete-target>
          "${CMAKE_CURRENT_SOURCE_DIR}/examples/prepared-injectors/concrete/types.hpp")
      set_tests_properties(native_repl_prepared_concrete PROPERTIES TIMEOUT 240)
      add_test(NAME native_repl_flags_generator
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/flags_generator_regression.py"
          $<TARGET_FILE:clang-tracer-prepare-injectors-native> "${CMAKE_CXX_COMPILER}")
      set_tests_properties(native_repl_flags_generator PROPERTIES TIMEOUT 120)
      add_test(NAME native_repl_nested_dependency_generator
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/flags_generator_regression.py"
          $<TARGET_FILE:clang-tracer-prepare-injectors-native> "${CMAKE_CXX_COMPILER}"
          nested-dependency)
      set_tests_properties(native_repl_nested_dependency_generator PROPERTIES TIMEOUT 120)
      add_test(NAME native_repl_prepared_history
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_prepared_history.sh"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:prepared-history-target>
          "${CMAKE_CURRENT_SOURCE_DIR}/examples/prepared-injectors/concrete/history.hpp")
      set_tests_properties(native_repl_prepared_history PROPERTIES TIMEOUT 240)
      # The hook's target-call bridge binds the target functions by name, so
      # the fixture exports them like a shared library does.
      add_executable(repl-context-target-calls-target
        tests/fixtures/context_target_calls/items.cpp)
      set_target_properties(repl-context-target-calls-target PROPERTIES
        CXX_STANDARD 17 ENABLE_EXPORTS ON)
      target_compile_options(repl-context-target-calls-target PRIVATE
        -g -O0 -fno-inline -fno-omit-frame-pointer -fcf-protection=none)
      add_test(NAME native_repl_context_target_calls
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_context_target_calls.sh"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:repl-context-target-calls-target>
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/context_target_calls")
      set_tests_properties(native_repl_context_target_calls PROPERTIES TIMEOUT 600)
      add_test(NAME native_repl_hidden_helper_symbols
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_hidden_helper_symbols.sh"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> $<TARGET_FILE:prepared-injectors-target>
          "${CMAKE_CURRENT_SOURCE_DIR}/examples/prepared-injectors/calculator.hpp"
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/hidden_writer_callback.cpp"
          "${CMAKE_CURRENT_BINARY_DIR}/compile_commands.json"
          "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}/include"
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/hidden_writer_mismatch_callback.cpp")
      set_tests_properties(native_repl_hidden_helper_symbols PROPERTIES TIMEOUT 180)
      add_test(NAME native_repl_sqlite_types
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_sqlite_types.sh"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer>
          $<TARGET_FILE:clang-tracer-server> $<TARGET_FILE:clang_tracer_agent>
          $<TARGET_FILE:prepared-methods-target>
          "${CMAKE_CURRENT_SOURCE_DIR}/examples/prepared-injectors/methods")
      set_tests_properties(native_repl_sqlite_types PROPERTIES TIMEOUT 180)
      foreach(_example methods state)
        add_test(NAME native_repl_prepared_${_example}
          COMMAND "${CMAKE_COMMAND}" -E env
            "CLANG_TRACER_PREPARED_BUILD=${CMAKE_CURRENT_BINARY_DIR}"
            "CLANG_TRACER_REPL=$<TARGET_FILE:clang-tracer-repl>"
            "CLANG_TRACER_SERVER=$<TARGET_FILE:clang-tracer-server>"
            "CLANG_TRACER_AGENT=$<TARGET_FILE:clang_tracer_agent>"
            "CLANG_TRACER_PREPARED_TARGET=$<TARGET_FILE:prepared-methods-target>"
            bash "${CMAKE_CURRENT_SOURCE_DIR}/examples/prepared-injectors/run-native.sh"
            --${_example} --smoke)
        set_tests_properties(native_repl_prepared_${_example} PROPERTIES TIMEOUT 120)
      endforeach()
      foreach(_example pointee polymorphic-pointee pimpl-pointer pimpl-reference pimpl-custom pimpl-roles)
        string(REPLACE "-" "_" _test_suffix "${_example}")
        if(_example MATCHES "^pimpl-")
          set(_prepared_example_target prepared-pimpl-target)
        else()
          set(_prepared_example_target prepared-${_example}-target)
        endif()
        add_test(NAME native_repl_prepared_${_test_suffix}
          COMMAND "${CMAKE_COMMAND}" -E env
            "CLANG_TRACER_PREPARED_BUILD=${CMAKE_CURRENT_BINARY_DIR}"
            "CLANG_TRACER_REPL=$<TARGET_FILE:clang-tracer-repl>"
            "CLANG_TRACER_SERVER=$<TARGET_FILE:clang-tracer-server>"
            "CLANG_TRACER_AGENT=$<TARGET_FILE:clang_tracer_agent>"
            "CLANG_TRACER_PREPARED_TARGET=$<TARGET_FILE:${_prepared_example_target}>"
            bash "${CMAKE_CURRENT_SOURCE_DIR}/examples/prepared-injectors/run-native.sh"
            --${_example} --smoke)
        set_tests_properties(native_repl_prepared_${_test_suffix} PROPERTIES TIMEOUT 120)
      endforeach()
      add_test(NAME native_repl_live_update
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_live_update.py"
          --compiler "${CMAKE_CXX_COMPILER}"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent>)
      set_tests_properties(native_repl_live_update PROPERTIES TIMEOUT 240)
      add_test(NAME native_repl_live_review
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_live_review.py"
          --compiler "${CMAKE_CXX_COMPILER}"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --agent $<TARGET_FILE:clang_tracer_agent>)
      set_tests_properties(native_repl_live_review PROPERTIES TIMEOUT 300)
      add_test(NAME native_repl_live_mock
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_live_mock.py"
          $<TARGET_FILE:clang-tracer-repl> $<TARGET_FILE:clang-tracer-server>
          $<TARGET_FILE:clang_tracer_agent> "${CMAKE_CXX_COMPILER}")
      set_tests_properties(native_repl_live_mock PROPERTIES TIMEOUT 300)
      foreach(_live_case IN ITEMS data migration)
        add_test(NAME native_repl_live_${_live_case}
          COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_live_data_and_migration.py"
            --case "${_live_case}" --compiler "${CMAKE_CXX_COMPILER}"
            --sdk "${CMAKE_CURRENT_SOURCE_DIR}/include"
            --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
            --agent $<TARGET_FILE:clang_tracer_agent>)
        set_tests_properties(native_repl_live_${_live_case} PROPERTIES TIMEOUT 240)
      endforeach()
      add_test(NAME native_repl_integration
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_native_integration.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --target $<TARGET_FILE:cpp-interceptors-target>
          --bool-target $<TARGET_FILE:signature-interceptor-fixture>
          --incompatible-agent $<TARGET_FILE:call-stacks-calculator>
          --callback "${CMAKE_CURRENT_SOURCE_DIR}/examples/cpp-interceptors/method.cpp")
      set_tests_properties(native_repl_integration PROPERTIES TIMEOUT 240)
      add_test(NAME native_repl_complex_integration
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_complex_integration.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --target $<TARGET_FILE:repl-complex-fixture>
          --header "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/repl_complex_types.hpp")
      set_tests_properties(native_repl_complex_integration PROPERTIES TIMEOUT 600)
      add_test(NAME native_repl_session_history
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/repl_session_history.py"
          --repl $<TARGET_FILE:clang-tracer-repl> --server $<TARGET_FILE:clang-tracer-server>
          --target $<TARGET_FILE:repl-complex-fixture>)
      set_tests_properties(native_repl_session_history PROPERTIES TIMEOUT 600)
      add_test(NAME native_repl_value_examples
        COMMAND "${CMAKE_COMMAND}" -E env
          "CLANG_TRACER_REPL=$<TARGET_FILE:clang-tracer-repl>"
          "CLANG_TRACER_SERVER=$<TARGET_FILE:clang-tracer-server>"
          "CLANG_TRACER_VALUES_TARGET=$<TARGET_FILE:repl-values-example-target>"
          bash "${CMAKE_CURRENT_SOURCE_DIR}/examples/native-repl-values/run.sh" all)
      set_tests_properties(native_repl_value_examples PROPERTIES TIMEOUT 600)
    endif()
  endif()
endfunction()
