# xvboot: the process a title runs in, plus offline inspection/shader CLI commands.
if(WIN32)
  add_executable(xvboot main.cpp bootstrap.cpp xvboot.manifest)
  target_link_libraries(xvboot PRIVATE xv_cli xv_core xv_shader xv_graphics xv_surface xv_input
    xv_options xv_version xv_launcher xv_host xv_runtime)
  if(MSVC)
    target_link_options(xvboot PRIVATE /MAP)
  endif()
  xv_deploy_agility(xvboot)
  if(XV_DXVK)
    xv_deploy_dxvk(xvboot)
  endif()
else()
  add_executable(xvboot main.cpp)
  target_link_libraries(xvboot PRIVATE xv_cli xv_core xv_shader xv_graphics xv_input
    xv_options xv_version xv_launcher xv_host)
endif()
