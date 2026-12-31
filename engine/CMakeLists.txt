add_library(rh_core STATIC
  src/filesystem.cpp
  src/rules.cpp
  src/sandbox.cpp
  src/assistant.cpp
  src/planner.cpp
  src/job_store.cpp
  src/local_hub.cpp
  src/metadata.cpp
  src/collector.cpp
  src/automation.cpp
  src/automation_runtime.cpp
)

target_compile_features(rh_core PUBLIC cxx_std_20)
target_include_directories(rh_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_include_directories(rh_core SYSTEM PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party")
target_include_directories(rh_core PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_include_directories(rh_core SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/httplib")

configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/include/renamehub/version.hpp.in"
  "${CMAKE_CURRENT_BINARY_DIR}/include/renamehub/version.hpp"
  @ONLY)
target_include_directories(rh_core PUBLIC "${CMAKE_CURRENT_BINARY_DIR}/include")

if(WIN32)
  target_link_libraries(rh_core PUBLIC bcrypt ws2_32 winhttp winsqlite3 shell32 ole32 propsys)
endif()

add_executable(rh-hub src/main.cpp)
target_link_libraries(rh-hub PRIVATE rh_core)
if(WIN32)
  target_link_libraries(rh-hub PRIVATE shell32 ole32)
endif()
target_include_directories(rh-hub SYSTEM PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party/httplib")

if(BUILD_TESTING)
  add_executable(rh_core_tests tests/test_core.cpp)
  target_link_libraries(rh_core_tests PRIVATE rh_core)
  target_include_directories(rh_core_tests SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party")
  add_test(NAME rh_core_tests COMMAND rh_core_tests)

  foreach(test_target IN ITEMS
      rh_rules_v2_tests
      rh_metadata_v2_tests
      rh_metadata_v3_tests
      rh_collector_tests
      rh_automation_tests)
    if(test_target STREQUAL "rh_rules_v2_tests")
      set(test_source tests/test_rules_v2.cpp)
    elseif(test_target STREQUAL "rh_metadata_v2_tests")
      set(test_source tests/test_metadata_v2.cpp)
    elseif(test_target STREQUAL "rh_metadata_v3_tests")
      set(test_source tests/test_metadata_v3.cpp)
    elseif(test_target STREQUAL "rh_collector_tests")
      set(test_source tests/test_collector.cpp)
    else()
      set(test_source tests/test_automation.cpp)
    endif()
    add_executable(${test_target} ${test_source})
    target_link_libraries(${test_target} PRIVATE rh_core)
    target_include_directories(${test_target} SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party")
    add_test(NAME ${test_target} COMMAND ${test_target})
  endforeach()

  foreach(extra_test IN ITEMS
      rh_automation_runtime_tests
      rh_safety_tests
      rh_safety_v3_tests
      rh_script_ai_tests
      rh_rules_v3_tests)
    if(extra_test STREQUAL "rh_automation_runtime_tests")
      set(extra_source tests/test_automation_runtime.cpp)
    elseif(extra_test STREQUAL "rh_safety_tests")
      set(extra_source tests/test_safety.cpp)
    elseif(extra_test STREQUAL "rh_safety_v3_tests")
      set(extra_source tests/test_safety_v3.cpp)
    elseif(extra_test STREQUAL "rh_rules_v3_tests")
      set(extra_source tests/test_rules_v3.cpp)
    else()
      set(extra_source tests/test_script_ai.cpp)
    endif()
    add_executable(${extra_test} ${extra_source})
    target_link_libraries(${extra_test} PRIVATE rh_core)
    target_include_directories(${extra_test} SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party")
    add_test(NAME ${extra_test} COMMAND ${extra_test})
  endforeach()

  # RULE-018 remote assistant mock-server tests use the vendored httplib.
  target_include_directories(rh_script_ai_tests SYSTEM PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/httplib")
endif()

if(WIN32)
  add_executable(rh-service service/rh_service.cpp)
  target_link_libraries(rh-service PRIVATE rh_core advapi32 wtsapi32 winhttp userenv shell32)

  add_library(RenameHubShellExt SHARED
    shell/RenameHubShellExt.cpp
    shell/RenameHubShellExt.def)
  target_link_libraries(RenameHubShellExt PRIVATE ole32 shell32 shlwapi advapi32)
  set_target_properties(RenameHubShellExt PROPERTIES
    OUTPUT_NAME "RenameHubShellExt"
    PREFIX "")

  add_executable(rh_shell_ext_test tests/shell_ext_test.cpp)
  target_link_libraries(rh_shell_ext_test PRIVATE ole32 shell32 shlwapi)
  if(BUILD_TESTING)
    add_test(NAME rh_shell_ext_lifecycle
      COMMAND rh_shell_ext_test --lifecycle $<TARGET_FILE:RenameHubShellExt>)
  endif()
endif()
