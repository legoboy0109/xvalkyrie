if(XV_VULKAN)
  add_executable(xvalkyrie-vk-check vulkan_check.cpp)
  target_link_libraries(xvalkyrie-vk-check PRIVATE xv_options xv_vulkan nlohmann_json::nlohmann_json)
endif()
