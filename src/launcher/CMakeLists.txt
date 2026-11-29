# Title metadata, game library discovery, and shared user/debug configuration.
# Independent of console runtime implementations so the UI launcher stays lightweight.
add_library(xv_launcher STATIC launch.cpp config.cpp compatibility.cpp debug.cpp library.cpp update.cpp)
target_include_directories(xv_launcher PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(xv_launcher
  PUBLIC xv_core xv_input nlohmann_json::nlohmann_json
  PRIVATE xv_options xv_compat_data xv_graphics xv_host xv_appx xv_pri xv_game_config xv_pe xv_analysis xv_xvd xv_loader)
if(WIN32)
  target_link_libraries(xv_launcher PRIVATE winhttp shell32)
endif()
