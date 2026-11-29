add_library(xv_gl STATIC gl.c)
target_include_directories(xv_gl SYSTEM PUBLIC ${glfw_SOURCE_DIR}/deps)

set(xv_font "${PROJECT_BINARY_DIR}/generated/app/gui/font_roboto.cpp")
add_custom_command(OUTPUT "${xv_font}"
  COMMAND ${CMAKE_COMMAND} "-DINPUT=${imgui_SOURCE_DIR}/misc/fonts/Roboto-Medium.ttf" "-DOUTPUT=${xv_font}"
    -DNAME=xv_font_roboto -P "${PROJECT_SOURCE_DIR}/cmake/Embed.cmake"
  DEPENDS "${imgui_SOURCE_DIR}/misc/fonts/Roboto-Medium.ttf" "${PROJECT_SOURCE_DIR}/cmake/Embed.cmake" VERBATIM)

add_library(xv_gui STATIC debug_options.cpp desktop.cpp file_dialog.cpp keys.cpp logo.cpp
  properties.cpp settings.cpp theme.cpp widgets.cpp "${xv_font}")
target_include_directories(xv_gui SYSTEM PRIVATE ${stb_SOURCE_DIR})
target_compile_definitions(xv_gui PRIVATE GLFW_INCLUDE_NONE)
target_link_libraries(xv_gui PRIVATE xv_core xv_shader xv_launcher xv_host xv_graphics xv_input
  xv_options xv_version xv_imgui xv_gl glfw nfd Threads::Threads)

add_executable(xvalkyrie main.cpp)
target_link_libraries(xvalkyrie PRIVATE xv_gui xv_core xv_graphics xv_input xv_options xv_version xv_launcher xv_host)
if(MSVC)
  target_link_options(xvalkyrie PRIVATE /SUBSYSTEM:WINDOWS /ENTRY:wmainCRTStartup)
endif()
add_dependencies(xvalkyrie xvboot)
