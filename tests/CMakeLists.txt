set(xv_test_sources
  tests.cpp
  pe_directories.cpp
  loader_image.cpp
  xvd.cpp
  pri.cpp
  debug_settings.cpp
  dlc.cpp
  console_opcodes.cpp)

if(WIN32)
  list(APPEND xv_test_sources
    gameruntime.cpp
    dlc_package.cpp
    dstorage.cpp
    console_shader.cpp
    memory.cpp
    timers.cpp
    placement.cpp
    frame_events.cpp
    d3d12x.cpp
    d3d12x_memory.cpp
    d3d12x_formats.cpp
    d3d12x_objects.cpp
    xg.cpp
    d3d12x_descriptors.cpp
    d3d12x_queues.cpp
    xapu.cpp
    console_model.cpp
    d3d12x_resources.cpp
    d3d12x_dispatch.cpp)
endif()

# Excluded from default `all` builds so normal app edits don't compile the test suite unless asked.
add_executable(xv_tests EXCLUDE_FROM_ALL ${xv_test_sources})
set_target_properties(xv_tests PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
  RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_CURRENT_BINARY_DIR}"
  RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_CURRENT_BINARY_DIR}"
  RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_CURRENT_BINARY_DIR}"
  RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${CMAKE_CURRENT_BINARY_DIR}")

target_link_libraries(xv_tests PRIVATE xv_options xv_pe xv_core xv_catch xv_xvd xv_pri xv_loader
  xv_shader xv_launcher xv_graphics)
if(XV_VULKAN)
  target_link_libraries(xv_tests PRIVATE xv_vulkan)
  target_compile_definitions(xv_tests PRIVATE XV_HAS_VULKAN_BACKEND=1)
endif()

if(WIN32)
  target_link_libraries(xv_tests PRIVATE xv_runtime_common xv_runtime_libs xv_graphics_dxvk opus d3dcompiler d3d12 dxgi)
  target_compile_definitions(xv_tests PRIVATE CATCH_CONFIG_NO_WINDOWS_SEH)
  xv_deploy_agility(xv_tests LAYERS)
endif()

if(XV_PCH)
  target_precompile_headers(xv_tests PRIVATE <catch2/catch.hpp> <nlohmann/json.hpp> <filesystem> <string> <vector>)
  set_source_files_properties(tests.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
  if(WIN32)
    set_source_files_properties(d3d12x.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
  endif()
endif()

find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME fixture COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/corpus/generate.py"
  --all "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(fixture PROPERTIES FIXTURES_SETUP pe_file)

add_test(NAME parsers COMMAND xv_tests WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(parsers PROPERTIES FIXTURES_REQUIRED pe_file)

if(XV_VULKAN)
  add_test(NAME vulkan_readback COMMAND xvboot vulkan-check)
  set_tests_properties(vulkan_readback PROPERTIES TIMEOUT 30 FAIL_REGULAR_EXPRESSION "Validation Error|VUID-")
endif()
