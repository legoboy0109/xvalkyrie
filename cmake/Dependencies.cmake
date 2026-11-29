include(FetchContent)

function(xv_dependency name repo version digest)
  FetchContent_Declare(${name}
    URL "https://codeload.github.com/${repo}/tar.gz/refs/tags/${version}"
    URL_HASH "SHA256=${digest}"
    INACTIVITY_TIMEOUT 20
    SYSTEM ${ARGN})
  FetchContent_MakeAvailable(${name})
  set(${name}_SOURCE_DIR "${${name}_SOURCE_DIR}" PARENT_SCOPE)
endfunction()

set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
set(SPDLOG_FMT_EXTERNAL ON CACHE BOOL "" FORCE)
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
set(PUGIXML_INSTALL OFF CACHE BOOL "" FORCE)
set(PUGIXML_NO_XPATH ON CACHE BOOL "" FORCE)
set(NFD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(NFD_INSTALL OFF CACHE BOOL "" FORCE)
if(UNIX AND NOT APPLE)
  set(NFD_PORTAL ON CACHE BOOL "" FORCE)
endif()

xv_dependency(fmt fmtlib/fmt 11.1.4 ac366b7b4c2e9f0dde63a59b3feb5ee59b67974b14ee5dc9ea8ad78aa2c1ee1e)
xv_dependency(spdlog gabime/spdlog v1.15.3 15a04e69c222eb6c01094b5c7ff8a249b36bb22788d72519646fb85feb267e67)
xv_dependency(json nlohmann/json v3.11.3 0d8ef5af7f9794e3263480193c491549b2ba6cc74bb018906202ada498a79406)
xv_dependency(pugixml zeux/pugixml v1.15 b39647064d9e28297a34278bfb897092bf33b7c487906ddfc094c9e8868bddcb)
xv_dependency(glfw glfw/glfw 3.4 c038d34200234d071fae9345bc455e4a8f2f544ab60150765d7704e08f3dac01)
xv_dependency(imgui ocornut/imgui v1.91.9b 8e1bbc76c71d74fef2fb85db7e7ca8eba13d6a86623c54992b60162db554ffdb)
xv_dependency(nfd btzy/nativefiledialog-extended v1.2.1 443697a857c4efacbe08cdaf5182724fa9d9b9a79b8feff2a1601bde1df46b07)

FetchContent_Declare(stb
  URL "https://codeload.github.com/nothings/stb/tar.gz/5736b15f7ea0ffb08dd38af21067c314d6a3aae9"
  URL_HASH "SHA256=d00921d49b06af62aa6bfb97c1b136bec661dd11dd4eecbcb0da1f6da7cedb4c"
  INACTIVITY_TIMEOUT 20
  SYSTEM)
FetchContent_MakeAvailable(stb)

# Vulkan-Headers + volk: dynamic Vulkan 1.3 loading with zero external SDK installation on Windows or Linux.
xv_dependency(vulkan_headers KhronosGroup/Vulkan-Headers v1.3.296 e204e0b3c19f622d197df945737f5db913d6621830999b8578d34e80a7c90585 SOURCE_SUBDIR include)
xv_dependency(volk zeux/volk vulkan-sdk-1.3.296.0 8ffd0e81e29688f4abaa39e598937160b098228f37503903b10d481d4862ab85 SOURCE_SUBDIR cmake)

add_library(xv_volk STATIC "${volk_SOURCE_DIR}/volk.c")
target_include_directories(xv_volk SYSTEM PUBLIC "${vulkan_headers_SOURCE_DIR}/include" "${volk_SOURCE_DIR}")
target_compile_definitions(xv_volk PUBLIC VK_NO_PROTOTYPES)
if(NOT WIN32)
  target_link_libraries(xv_volk PUBLIC ${CMAKE_DL_LIBS})
endif()

add_library(xv_imgui STATIC
  ${imgui_SOURCE_DIR}/imgui.cpp ${imgui_SOURCE_DIR}/imgui_draw.cpp
  ${imgui_SOURCE_DIR}/imgui_tables.cpp ${imgui_SOURCE_DIR}/imgui_widgets.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp ${imgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp)
target_include_directories(xv_imgui SYSTEM PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
target_compile_definitions(xv_imgui PUBLIC IMGUI_IMPL_VULKAN_USE_VOLK VK_NO_PROTOTYPES GLFW_INCLUDE_NONE)
target_link_libraries(xv_imgui PUBLIC xv_volk PRIVATE glfw)

if(BUILD_TESTING)
  xv_dependency(catch2 catchorg/Catch2 v2.13.10 d54a712b7b1d7708bc7a819a8e6e47b2fde9536f487b89ccbca295072a7d9943 SOURCE_SUBDIR single_include)
  add_library(xv_catch INTERFACE)
  target_include_directories(xv_catch SYSTEM INTERFACE ${catch2_SOURCE_DIR}/single_include)
endif()

if(WIN32)
  # libopus, a static library: the Series console's audio decoder (xapu.dll) takes Opus packets.
  block()
    set(BUILD_TESTING OFF)
    set(OPUS_BUILD_SHARED_LIBRARY OFF)
    set(OPUS_BUILD_TESTING OFF)
    set(OPUS_BUILD_PROGRAMS OFF)
    set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF)
    set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF)
    set(OPUS_PACKAGE_VERSION 1.5.2)
    xv_dependency(opus xiph/opus v1.5.2 9480e329e989f70d69886ded470c7f8cfe6c0667cc4196d4837ac9e668fb7404)
  endblock()

  # The DirectX 12 Agility SDK for Windows hosts whose built-in runtime predates newer GDK features.
  set(XV_AGILITY_VERSION 620)
  FetchContent_Declare(xv_agility
    URL "https://api.nuget.org/v3-flatcontainer/microsoft.direct3d.d3d12/1.620.2/microsoft.direct3d.d3d12.1.620.2.nupkg"
    URL_HASH "SHA256=70489669c2bbeaf318b62d72b0ac3e753d521387bfc848c9763791c4e920bfcc"
    DOWNLOAD_NAME agility.zip)
  FetchContent_MakeAvailable(xv_agility)

  # Official Microsoft DirectX Shader Compiler (dxcompiler.dll + dxil.dll) for SM6 / SPIR-V shaders.
  FetchContent_Declare(xv_dxc
    URL "https://api.nuget.org/v3-flatcontainer/microsoft.direct3d.dxc/1.8.2505.32/microsoft.direct3d.dxc.1.8.2505.32.nupkg"
    URL_HASH "SHA256=c6e82b70c14552f1dd58e4a79c93eeab1567eeb0a9ee63a51564c410429bce3e"
    DOWNLOAD_NAME dxc.zip)
  FetchContent_MakeAvailable(xv_dxc)

  if(XV_VULKAN)
    if(NOT XV_DXVK)
      FetchContent_Declare(xv_dxvk_bin
        URL "https://github.com/doitsujin/dxvk/releases/download/v2.5.3/dxvk-2.5.3.tar.gz"
        URL_HASH "SHA256=d8e6ef7d1168095165e1f8a98c7d5a4485b080467bb573d2a9ef3e3d79ea1eb8")
      FetchContent_MakeAvailable(xv_dxvk_bin)
    endif()
    FetchContent_Declare(xv_vkd3d_bin
      URL "https://github.com/HansKristian-Work/vkd3d-proton/releases/download/v2.14.1/vkd3d-proton-2.14.1.tar.zst"
      URL_HASH "SHA256=ac70ccfe01d610b51ca67a0a44e4f24f5da29c665facc0c2faf47e0818d23168")
    FetchContent_MakeAvailable(xv_vkd3d_bin)
  endif()

  function(xv_copy_runtime_dlls_to dest_dir target_name use_outputs)
    set(outputs
      "${dest_dir}/D3D12/D3D12Core.dll"
      "${dest_dir}/D3D12/d3d12SDKLayers.dll"
      "${dest_dir}/D3D12/LICENSE.txt"
      "${dest_dir}/dxcompiler.dll"
      "${dest_dir}/dxil.dll")
    set(cmds
      COMMAND ${CMAKE_COMMAND} -E make_directory "${dest_dir}/D3D12"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${xv_agility_SOURCE_DIR}/build/native/bin/x64/D3D12Core.dll"
        "${dest_dir}/D3D12/D3D12Core.dll"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${xv_agility_SOURCE_DIR}/build/native/bin/x64/d3d12SDKLayers.dll"
        "${dest_dir}/D3D12/d3d12SDKLayers.dll"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${xv_agility_SOURCE_DIR}/LICENSE.txt"
        "${dest_dir}/D3D12/LICENSE.txt"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${xv_dxc_SOURCE_DIR}/build/native/bin/x64/dxcompiler.dll"
        "${dest_dir}/dxcompiler.dll"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${xv_dxc_SOURCE_DIR}/build/native/bin/x64/dxil.dll"
        "${dest_dir}/dxil.dll")
    if(XV_VULKAN)
      list(APPEND outputs
        "${dest_dir}/vulkan/d3d12.dll"
        "${dest_dir}/vulkan/d3d12core.dll")
      list(APPEND cmds
        COMMAND ${CMAKE_COMMAND} -E make_directory "${dest_dir}/vulkan"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${xv_vkd3d_bin_SOURCE_DIR}/x64/d3d12.dll"
          "${dest_dir}/vulkan/d3d12.dll"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${xv_vkd3d_bin_SOURCE_DIR}/x64/d3d12core.dll"
          "${dest_dir}/vulkan/d3d12core.dll")
      if(NOT XV_DXVK)
        list(APPEND outputs
          "${dest_dir}/vulkan/d3d11.dll"
          "${dest_dir}/vulkan/dxgi.dll")
        list(APPEND cmds
          COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${xv_dxvk_bin_SOURCE_DIR}/x64/d3d11.dll"
            "${dest_dir}/vulkan/d3d11.dll"
          COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${xv_dxvk_bin_SOURCE_DIR}/x64/dxgi.dll"
            "${dest_dir}/vulkan/dxgi.dll")
      endif()
    endif()
    if(use_outputs)
      add_custom_command(OUTPUT ${outputs} ${cmds} VERBATIM)
      add_custom_target(${target_name} DEPENDS ${outputs})
    else()
      add_custom_target(${target_name} ${cmds} VERBATIM)
    endif()
  endfunction()

  xv_copy_runtime_dlls_to("${XV_OUTPUT_DIR}" xv_runtime_dlls TRUE)

  function(xv_deploy_agility target)
    target_compile_definitions(${target} PRIVATE XV_AGILITY_VERSION=${XV_AGILITY_VERSION})
    if(target STREQUAL "xvboot" OR target STREQUAL "xvalkyrie")
      add_dependencies(${target} xv_runtime_dlls)
    else()
      xv_copy_runtime_dlls_to("$<TARGET_FILE_DIR:${target}>" "xv_dlls_${target}" FALSE)
      add_dependencies(${target} "xv_dlls_${target}")
    endif()
  endfunction()
endif()
