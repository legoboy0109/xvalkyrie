add_library(xv_analysis STATIC assessment.cpp modules.cpp)
target_include_directories(xv_analysis PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(xv_analysis PUBLIC nlohmann_json::nlohmann_json xv_core PRIVATE xv_options xv_host xv_pe xv_appx)
