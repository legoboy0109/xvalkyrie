add_library(xv_core STATIC settings.cpp log.cpp achievements.cpp dlc.cpp)
target_include_directories(xv_core PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(xv_core PUBLIC spdlog::spdlog PRIVATE xv_options nlohmann_json::nlohmann_json)
