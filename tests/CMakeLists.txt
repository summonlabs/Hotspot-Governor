# Hotspot Governor test suite.
# Copyright 2026 Summon Software Labs.
# SPDX-License-Identifier: Apache-2.0

set(HGM_TEST_SOURCES
  testing.cpp
  main.cpp
  test_foundation.cpp
  test_evidence.cpp
  test_frame.cpp
  test_detection.cpp
  test_attribution.cpp
  test_intervention.cpp
  test_governor.cpp
  test_persistence.cpp
  test_worker.cpp
  test_transport.cpp
  test_concurrency.cpp
  test_property.cpp
  test_adversarial.cpp
  test_hardening.cpp
)

add_executable(hgm_tests ${HGM_TEST_SOURCES})
target_link_libraries(hgm_tests PRIVATE hotspot_governor)
target_include_directories(hgm_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(hgm_tests PRIVATE ${HGM_WARNINGS})

add_test(NAME hgm_tests COMMAND hgm_tests)

foreach(hgm_suite foundation evidence frame detection attribution intervention governor persistence worker transport concurrency property adversarial hardening)
  add_test(NAME hgm_suite_${hgm_suite} COMMAND hgm_tests --suite ${hgm_suite})
endforeach()

if(HGM_BUILD_MULTIPROCESS_TESTS AND HGM_BUILD_TOOLS)
  add_executable(hgm_multiprocess_tests mp_main.cpp process.cpp testing.cpp)
  target_link_libraries(hgm_multiprocess_tests PRIVATE hotspot_governor)
  target_include_directories(hgm_multiprocess_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_compile_options(hgm_multiprocess_tests PRIVATE ${HGM_WARNINGS})
  add_test(NAME hgm_multiprocess COMMAND hgm_multiprocess_tests)
  set_tests_properties(hgm_multiprocess PROPERTIES ENVIRONMENT
    "HGM_COORDINATOR_BIN=$<TARGET_FILE:hgm_coordinator>;HGM_PUBLISHER_BIN=$<TARGET_FILE:hgm_publisher>")
endif()

# One case for each documented promise that was once broken.
foreach(part storage network governor rules tools)
  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/test_contract_${part}.cpp")
    set(target hgm_contract_${part})
    add_executable(${target} testing.cpp main.cpp process.cpp test_contract_${part}.cpp)
    target_link_libraries(${target} PRIVATE hotspot_governor)
    target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_options(${target} PRIVATE ${HGM_WARNINGS})
    if(HGM_BUILD_TOOLS)
      target_compile_definitions(${target} PRIVATE
        HGM_CLI_EXE="$<TARGET_FILE:hgm_cli>"
        HGM_COORDINATOR_EXE="$<TARGET_FILE:hgm_coordinator>"
        HGM_PUBLISHER_EXE="$<TARGET_FILE:hgm_publisher>")
      add_dependencies(${target} hgm_cli hgm_coordinator hgm_publisher)
    endif()
    if(HGM_BUILD_BENCH)
      target_compile_definitions(${target} PRIVATE HGM_BENCH_EXE="$<TARGET_FILE:hgm_bench>")
      add_dependencies(${target} hgm_bench)
    endif()
    add_test(NAME ${target} COMMAND ${target})
  endif()
endforeach()
