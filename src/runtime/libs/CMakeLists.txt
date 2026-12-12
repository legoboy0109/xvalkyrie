# Emulated Xbox console DLLs, organized by DLL name without extension.
add_library(xv_runtime_libs STATIC
  acphal/acphal_apu.cpp
  acphal/acphal_xma.cpp
  chad/chad_dsp.cpp
  combase/combase_activation.cpp
  combase/combase_application.cpp
  combase/combase_async.cpp
  combase/combase_collection.cpp
  combase/combase_dlc.cpp
  combase/combase_gamepad.cpp
  combase/combase_inert.cpp
  combase/combase_placeholder.cpp
  combase/combase_storage.cpp
  combase/combase_system_ui.cpp
  combase/combase_title_info.cpp
  d3d11_x/d3d11_x_descriptors.cpp
  d3d11_x/d3d11_x_device.cpp
  d3d11_x/d3d11_x_layout.cpp
  d3d11_x/d3d11_x_wrap.cpp
  d3d12_x/d3d12_x_adapter.cpp
  d3d12_x/d3d12_x_capture.cpp
  d3d12_x/d3d12_x_command_list.cpp
  d3d12_x/d3d12_x_descriptors.cpp
  d3d12_x/d3d12_x_device.cpp
  d3d12_x/d3d12_x_heaps.cpp
  d3d12_x/d3d12_x_indirect_bundle.cpp
  d3d12_x/d3d12_x_samples.cpp
  d3d12_x/d3d12_x_pipelines.cpp
  d3d12_x/d3d12_x_present.cpp
  dstorage_xs/dstorage_xs_factory.cpp
  dxcompiler_x/dxcompiler_x_compiler.cpp
  etwplus/etwplus_events.cpp
  gameinput/gameinput_device.cpp
  kernelx/kernelx_era.cpp
  kernelx/kernelx_locale.cpp
  kernelx/kernelx_storage.cpp
  kernelx/kernelx_watchdog.cpp
  kernelx/kernelx_win32.cpp
  kernelx/kernelx_window.cpp
  lamparray/lamparray_devices.cpp
  mfplat/mfplat_decoder.cpp
  mfplat/mfplat_video.cpp
  mmdevapi/mmdevapi_wasapi.cpp
  pixevt/pixevt_markers.cpp
  toolhelpx/toolhelpx_diagnostics.cpp
  winhttp/winhttp_achievements.cpp
  winhttp/winhttp_service.cpp
  xaudio2_9/xaudio2_9_engine.cpp
  xfrontpaneldisplay/xfrontpaneldisplay_panel.cpp
  xg_x/xg_x_bcpack.cpp
  xg_x/xg_x_bcpack_tables.cpp
  xg_x/xg_x_computer.cpp
  xg_x/xg_x_layout.cpp
  xgameruntime/xgameruntime_async.cpp
  xgameruntime/xgameruntime_runtime.cpp
  xgameruntime/xgameruntime_save.cpp
  xgameruntime/xgameruntime_slots.cpp
  xgameruntime/xgameruntime_store.cpp
  xgameruntime/xgameruntime_streaming.cpp
  xgameruntime/xgameruntime_system.cpp
  xgameruntime/xgameruntime_task_queue.cpp
  xgameruntime/xgameruntime_ui.cpp
  xgameruntime/xgameruntime_user.cpp
  xmem/xmem_pages.cpp
  xmem/xmem_placement.cpp)

target_include_directories(xv_runtime_libs PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_compile_definitions(xv_runtime_libs PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MINGW)
  # The MinGW cross-build (proton/README.md): generated C++/WinRT headers stand in for the
  # Windows SDK's, and proton/mingw has the few SDK headers mingw-w64 lacks...
  target_include_directories(xv_runtime_libs BEFORE PUBLIC
    "${XV_WINRT_INCLUDE_DIR}" "${PROJECT_SOURCE_DIR}/proton/mingw")
  # ...and the two media GUIDs it declares but never defines.
  target_sources(xv_runtime_libs PRIVATE "${PROJECT_SOURCE_DIR}/proton/mingw/media_guids.cpp")
endif()
target_link_libraries(xv_runtime_libs PUBLIC xv_shader PRIVATE
  xv_options xv_core xv_host xv_appx xv_game_config xv_runtime_common
  xv_graphics xv_graphics_d3d11 xv_graphics_dxvk xv_input xv_surface
  opus runtimeobject d3d11 d3d12 dxgi shlwapi onecore ole32 sapi ws2_32 mfuuid rpcrt4)

if(XV_PCH)
  target_precompile_headers(xv_runtime_libs PRIVATE <algorithm> <array> <atomic> <cstdint> <cstring>
    <filesystem> <fstream> <functional> <map> <memory> <mutex> <optional> <set> <span> <string>
    <string_view> <thread> <unordered_map> <vector> <windows.h> <d3d12.h>)
endif()
