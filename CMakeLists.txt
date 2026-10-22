cmake_minimum_required(VERSION 3.25)

# vcpkg: VCPKG_ROOT si está definido; si no, %USERPROFILE%\vcpkg.
if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(DEFINED ENV{VCPKG_ROOT})
    set(_vcpkg_root "$ENV{VCPKG_ROOT}")
  else()
    set(_vcpkg_root "$ENV{USERPROFILE}/vcpkg")
  endif()
  set(CMAKE_TOOLCHAIN_FILE "${_vcpkg_root}/scripts/buildsystems/vcpkg.cmake" CACHE FILEPATH "")
endif()
set(VCPKG_TARGET_TRIPLET "x64-windows-static-md" CACHE STRING "")

project(Visor LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(libjpeg-turbo CONFIG REQUIRED)
find_package(SPNG CONFIG REQUIRED)
find_package(wil CONFIG REQUIRED)
find_package(WebP CONFIG REQUIRED)
find_package(GIF REQUIRED)
find_package(lcms2 CONFIG REQUIRED)

add_executable(Visor WIN32
  src/app/main.cpp
  src/app/App.cpp
  src/app/Window.cpp
  src/app/Visor.manifest
  src/render/GpuDevice.cpp
  src/render/GpuImage.cpp
  src/render/Renderer.cpp
  src/view/ViewState.cpp
  src/pipeline/MappedFile.cpp
  src/pipeline/DecodeScheduler.cpp
  src/pipeline/ImageCache.cpp
  src/pipeline/FolderModel.cpp
  src/decode/Decoder.cpp
  src/decode/ColorManager.cpp
  src/decode/Exif.cpp
  src/decode/GifDecoder.cpp
  src/decode/JpegDecoder.cpp
  src/decode/PngDecoder.cpp
  src/decode/WebpDecoder.cpp
  src/decode/WicDecoder.cpp
)

target_include_directories(Visor PRIVATE src)
target_compile_definitions(Visor PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(Visor PRIVATE /W4 /permissive- /utf-8 /MP /EHsc)
set_property(TARGET Visor PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)

target_link_libraries(Visor PRIVATE
  $<IF:$<TARGET_EXISTS:libjpeg-turbo::turbojpeg>,libjpeg-turbo::turbojpeg,libjpeg-turbo::turbojpeg-static>
  $<IF:$<TARGET_EXISTS:spng::spng>,spng::spng,spng::spng_static>
  WIL::WIL
  WebP::webp WebP::webpdemux
  GIF::GIF
  lcms2::lcms2
  d3d11 dxgi d2d1 dwrite dcomp dwmapi shlwapi windowscodecs propsys
)
