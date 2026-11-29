# The commands that look at a title without running it.
add_library(xv_cli STATIC cli.cpp)
target_include_directories(xv_cli PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(xv_cli PRIVATE xv_options xv_core xv_shader xv_launcher xv_appx xv_pri xv_pe
  xv_host xv_game_config xv_analysis xv_xvd xv_loader)
if(XV_VULKAN)
  target_link_libraries(xv_cli PRIVATE xv_vulkan)
  target_compile_definitions(xv_cli PRIVATE XV_HAS_VULKAN_BACKEND=1)
endif()
if(WIN32)
  target_link_libraries(xv_cli PRIVATE xv_runtime xv_runtime_modules)
endif()
