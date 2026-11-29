# Standalone console shader container inspector and GCN/RDNA -> HLSL translator.
add_library(xv_shader STATIC
  ${PROJECT_SOURCE_DIR}/src/runtime/modules/console_shader.cpp
  ${PROJECT_SOURCE_DIR}/src/runtime/modules/console_shader_rdna.cpp)
target_include_directories(xv_shader PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(xv_shader PRIVATE xv_options xv_core xv_host Threads::Threads)
if(XV_PCH)
  target_precompile_headers(xv_shader PRIVATE <algorithm> <array> <cstdint> <filesystem> <map> <memory> <mutex> <optional> <set> <span> <string> <string_view> <unordered_map> <vector>)
endif()
