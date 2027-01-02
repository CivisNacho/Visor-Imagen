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
set(VCPKG_OVERLAY_TRIPLETS "${CMAKE_CURRENT_SOURCE_DIR}/triplets" CACHE STRING "")
set(VCPKG_TARGET_TRIPLET "x64-windows-visor" CACHE STRING "")

project(Visor LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(libjpeg-turbo CONFIG REQUIRED)
find_package(SPNG CONFIG REQUIRED)
find_package(wil CONFIG REQUIRED)
find_package(WebP CONFIG REQUIRED)
find_package(GIF REQUIRED)
find_package(lcms2 CONFIG REQUIRED)
find_package(libavif CONFIG REQUIRED)
find_package(hwy CONFIG REQUIRED)
find_package(unofficial-brotli CONFIG REQUIRED)

# libjxl solo trae pkg-config en vcpkg: se enlaza a mano (estático).
find_path(JXL_INCLUDE_DIR jxl/decode.h REQUIRED)
foreach(_lib IN ITEMS jxl jxl_cms jxl_threads)
  find_library(JXL_${_lib}_RELEASE NAMES ${_lib} ${_lib}-static
    PATHS "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/lib" NO_DEFAULT_PATH REQUIRED)
  find_library(JXL_${_lib}_DEBUG NAMES ${_lib} ${_lib}-static
    PATHS "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/debug/lib" NO_DEFAULT_PATH REQUIRED)
endforeach()
add_library(libjxl INTERFACE)
target_include_directories(libjxl INTERFACE "${JXL_INCLUDE_DIR}")
target_compile_definitions(libjxl INTERFACE JXL_STATIC_DEFINE JXL_CMS_STATIC_DEFINE JXL_THREADS_STATIC_DEFINE)
foreach(_lib IN ITEMS jxl jxl_cms jxl_threads)
  target_link_libraries(libjxl INTERFACE optimized "${JXL_${_lib}_RELEASE}" debug "${JXL_${_lib}_DEBUG}")
endforeach()
target_link_libraries(libjxl INTERFACE hwy::hwy unofficial::brotli::brotlidec unofficial::brotli::brotlienc lcms2::lcms2)

# Shaders HLSL compilados con fxc del Windows SDK a cabeceras con el bytecode.
set(_kits_bin "$ENV{ProgramFiles\(x86\)}/Windows Kits/10/bin")
find_program(FXC fxc REQUIRED
  HINTS "${_kits_bin}/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/x64" "${_kits_bin}/x64")
set(SHADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/shaders")
file(MAKE_DIRECTORY "${SHADER_DIR}")
set(SHADER_HEADERS)
foreach(_shader IN ITEMS "YuvVs|vs_4_0|VsMain|Yuv" "YuvPs|ps_4_0|PsMain|Yuv" "OutputPs|ps_4_0|PsMain|Output")
  string(REPLACE "|" ";" _parts "${_shader}")
  list(GET _parts 0 _name)
  list(GET _parts 1 _profile)
  list(GET _parts 2 _entry)
  list(GET _parts 3 _file)
  add_custom_command(
    OUTPUT "${SHADER_DIR}/${_name}.h"
    COMMAND "${FXC}" /nologo /O3 /WX /T ${_profile} /E ${_entry} /Vn k${_name}
            /Fh "${SHADER_DIR}/${_name}.h" "${CMAKE_CURRENT_SOURCE_DIR}/src/render/${_file}.hlsl"
    DEPENDS src/render/${_file}.hlsl
    COMMENT "fxc ${_name}")
  list(APPEND SHADER_HEADERS "${SHADER_DIR}/${_name}.h")
endforeach()

add_executable(Visor WIN32
  ${SHADER_HEADERS}
  src/render/Yuv.hlsl
  src/render/Output.hlsl
  src/render/YuvConverter.cpp
  src/render/Display.cpp
  src/app/main.cpp
  src/app/App.cpp
  src/app/Trace.cpp
  src/app/Window.cpp
  src/app/Registration.cpp
  src/app/Resident.cpp
  src/app/Visor.manifest
  src/app/Visor.rc
  src/i18n/Strings.cpp
  src/render/GpuDevice.cpp
  src/render/GpuImage.cpp
  src/render/Renderer.cpp
  src/render/TilePyramid.cpp
  src/view/ViewState.cpp
  src/ui/Overlay.cpp
  src/update/Updater.cpp
  src/pipeline/MappedFile.cpp
  src/pipeline/DecodeScheduler.cpp
  src/pipeline/ImageCache.cpp
  src/pipeline/FolderModel.cpp
  src/isolation/DecodeHost.cpp
  src/decode/Decoder.cpp
  src/decode/SafeDecode.cpp
  src/decode/AvifDecoder.cpp
  src/decode/JxlImageDecoder.cpp
  src/decode/ColorManager.cpp
  src/decode/Exif.cpp
  src/decode/GifDecoder.cpp
  src/decode/JpegDecoder.cpp
  src/decode/JpegSplit.cpp
  src/decode/Parallel.cpp
  src/decode/PngDecoder.cpp
  src/decode/WebpDecoder.cpp
  src/decode/WicDecoder.cpp
)

set(TURBOJPEG $<IF:$<TARGET_EXISTS:libjpeg-turbo::turbojpeg>,libjpeg-turbo::turbojpeg,libjpeg-turbo::turbojpeg-static>)

# Perfilado (preset x64-profile): el mismo código optimizado que Release, más símbolos y marcadores ETW.
option(VISOR_PROFILE "Release con símbolos (.pdb) y marcadores ETW" OFF)

function(visor_defaults target)
  target_include_directories(${target} PRIVATE src)
  target_compile_definitions(${target} PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8 /MP /EHsc)
  if(VISOR_PROFILE)
    target_compile_definitions(${target} PRIVATE VISOR_PROFILE)
    target_compile_options(${target} PRIVATE $<$<CONFIG:Release>:/Zi>)
    # /DEBUG desactiva por defecto OPT:REF y OPT:ICF: se piden para que el ejecutable sea el de Release.
    target_link_options(${target} PRIVATE $<$<CONFIG:Release>:/DEBUG:FULL /OPT:REF /OPT:ICF /INCREMENTAL:NO>)
  endif()
endfunction()

visor_defaults(Visor)
target_include_directories(Visor PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
set_source_files_properties(src/render/Yuv.hlsl src/render/Output.hlsl PROPERTIES VS_TOOL_OVERRIDE "None")
set_property(TARGET Visor PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)

target_link_libraries(Visor PRIVATE
  ${TURBOJPEG}
  $<IF:$<TARGET_EXISTS:spng::spng>,spng::spng,spng::spng_static>
  WIL::WIL
  WebP::webp WebP::webpdemux
  GIF::GIF
  lcms2::lcms2
  avif
  libjxl
  d3d11 dxgi d2d1 dwrite dcomp dwmapi shlwapi windowscodecs propsys
  winhttp bcrypt delayimp
)
# Solo se carga al buscar actualizaciones.
target_link_options(Visor PRIVATE /DELAYLOAD:winhttp.dll)

# Proceso aislado: decodificadores de mayor riesgo (parser PSD propio, libheif/libde265 en DLL, lunasvg).
# Visor.exe nunca carga estas librerías.
find_package(libheif CONFIG REQUIRED)
find_package(TIFF REQUIRED)
find_package(lunasvg CONFIG REQUIRED)
find_package(ZLIB REQUIRED)
set(DECODE_HOST_SOURCES
  src/decode/PsdDecoder.cpp
  src/decode/HeifDecoder.cpp
  src/decode/SvgDecoder.cpp
  src/decode/TiffDecoder.cpp
  src/decode/ColorManager.cpp
  src/decode/Parallel.cpp
  src/decode/SafeDecode.cpp
  src/pipeline/MappedFile.cpp
)
add_executable(VisorDecode WIN32 src/isolation/decode_main.cpp src/app/Trace.cpp ${DECODE_HOST_SOURCES})
visor_defaults(VisorDecode)
set_property(TARGET VisorDecode PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
target_link_libraries(VisorDecode PRIVATE ${TURBOJPEG} lcms2::lcms2 heif TIFF::TIFF lunasvg::lunasvg ZLIB::ZLIB WIL::WIL)
add_dependencies(Visor VisorDecode)

# Runtime de MSVC (msvcp140*.dll, vcruntime140*.dll, concrt140.dll) junto al ejecutable: ni la carpeta de salida
# ni el paquete MSIX dependen de que el sistema tenga instalado el redistribuible de Visual C++.
set(CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS_SKIP TRUE)
include(InstallRequiredSystemLibraries)
if(MSVC_CRT_DIR AND EXISTS "${MSVC_CRT_DIR}/vcruntime140_threads.dll")
  list(APPEND CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS "${MSVC_CRT_DIR}/vcruntime140_threads.dll")
endif()
if(CMAKE_VS_PLATFORM_NAME STREQUAL "ARM64")
  # En ARM64, vcruntime140_1.dll es un binario ARM64EC (cabecera PE x64 0x8664); __CxxFrameHandler4 ya va en vcruntime140.dll.
  list(FILTER CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS EXCLUDE REGEX "vcruntime140_1\\.dll$")
endif()
if(CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS)
  add_custom_command(TARGET Visor POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS} $<TARGET_FILE_DIR:Visor>
    COMMAND_EXPAND_LISTS)
endif()

# Instalador (packaging/make-setup.ps1): VisorSetup.exe lleva dentro Visor, sus DLL y VisorUninstall.exe, comprimidos con
# makecab, que viene con Windows. Con el runtime estático y solo DLL del sistema: se ejecuta antes de instalar nada.
if(NOT VISOR_VERSION)  # con -D, en las pruebas de la actualización
  set(VISOR_VERSION "1.2.0")
endif()
string(REPLACE "." "," VISOR_VERSION_COMMAS "${VISOR_VERSION}")

# Actualizaciones (src/update). La clave pública la crea packaging/make-update-key.ps1; sin ella, Visor se compila igual
# pero no busca actualizaciones. Los otros dos valores solo cambian en las pruebas: otra carpeta, otro registro, otro servidor.
set(VISOR_NAME "Visor" CACHE STRING "Nombre de la instalación")
set(VISOR_UPDATE_URL "https://github.com/CivisNacho/Visor-Imagen/releases" CACHE STRING "Releases")
set(VISOR_UPDATE_KEY_FILE "${CMAKE_CURRENT_SOURCE_DIR}/packaging/update-key.pub" CACHE FILEPATH "Clave pública")
set(VISOR_UPDATE_KEY "")
if(EXISTS "${VISOR_UPDATE_KEY_FILE}")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${VISOR_UPDATE_KEY_FILE}")
  file(STRINGS "${VISOR_UPDATE_KEY_FILE}" VISOR_UPDATE_KEY REGEX "^[0-9a-f]+$" LIMIT_COUNT 1)
endif()
# Solo para los archivos que los usan: cambiar de versión no recompila todo Visor.
set_source_files_properties(src/ui/Overlay.cpp PROPERTIES COMPILE_DEFINITIONS "VISOR_VERSION=\"${VISOR_VERSION}\"")
set_source_files_properties(src/app/Registration.cpp PROPERTIES COMPILE_DEFINITIONS "VISOR_NAME=\"${VISOR_NAME}\"")
set_source_files_properties(src/update/Updater.cpp PROPERTIES COMPILE_DEFINITIONS
  "VISOR_VERSION=\"${VISOR_VERSION}\";VISOR_NAME=\"${VISOR_NAME}\";VISOR_UPDATE_URL=\"${VISOR_UPDATE_URL}\";VISOR_UPDATE_KEY=\"${VISOR_UPDATE_KEY}\"")
set(SETUP_DIR "${CMAKE_CURRENT_BINARY_DIR}/setup")
add_executable(VisorUninstall WIN32 EXCLUDE_FROM_ALL
  src/setup/Setup.cpp src/setup/Setup.rc src/setup/Setup.manifest src/i18n/Strings.cpp)
add_executable(VisorSetup WIN32 EXCLUDE_FROM_ALL
  src/setup/Setup.cpp src/setup/Setup.rc src/setup/Setup.manifest src/i18n/Strings.cpp
  src/setup/Payload.rc "${SETUP_DIR}/payload.cab")
foreach(_target IN ITEMS VisorUninstall VisorSetup)
  visor_defaults(${_target})
  target_compile_definitions(${_target} PRIVATE VISOR_NAME="${VISOR_NAME}" VISOR_VERSION="${VISOR_VERSION}" VISOR_VERSION_COMMAS=${VISOR_VERSION_COMMAS})
  target_link_libraries(${_target} PRIVATE WIL::WIL comctl32 setupapi shell32 ole32 advapi32)
  target_link_options(${_target} PRIVATE /DEPENDENTLOADFLAG:0x800)
  set_property(TARGET ${_target} PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endforeach()
target_include_directories(VisorSetup PRIVATE "${SETUP_DIR}")
set_source_files_properties(src/setup/Payload.rc PROPERTIES OBJECT_DEPENDS "${SETUP_DIR}/payload.cab")

set(_setup_files "$<TARGET_FILE:Visor>" "$<TARGET_FILE:VisorDecode>" "$<TARGET_FILE:VisorUninstall>"
  "$<TARGET_FILE_DIR:Visor>/heif.dll" "$<TARGET_FILE_DIR:Visor>/libde265.dll"
  ${CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS} "${CMAKE_CURRENT_SOURCE_DIR}/THIRD_PARTY_NOTICES.txt")
list(JOIN _setup_files "\"\n\"" _setup_lines)
file(GENERATE OUTPUT "${SETUP_DIR}/payload-$<CONFIG>.ddf" CONTENT ".Set DiskDirectory1=\"${SETUP_DIR}\"
.Set CabinetNameTemplate=payload.cab
.Set InfFileName=nul
.Set RptFileName=nul
.Set MaxDiskSize=0
.Set Cabinet=on
.Set Compress=on
.Set CompressionType=LZX
.Set CompressionMemory=21
\"${_setup_lines}\"
")
add_custom_command(OUTPUT "${SETUP_DIR}/payload.cab"
  COMMAND "$ENV{SystemRoot}/System32/makecab.exe" /V1 /F "${SETUP_DIR}/payload-$<CONFIG>.ddf"
  DEPENDS Visor VisorDecode VisorUninstall THIRD_PARTY_NOTICES.txt
  COMMENT "Comprimiendo los archivos del instalador")

# Fuzzers (libFuzzer + AddressSanitizer de MSVC). Preset x64-fuzz, configuración Release.
# Pruebas de humo (ctest --preset x64): cada imagen se dibuja fuera de pantalla con --dump, sin ventana
# visible, y el proceso debe terminar bien. Los PNG quedan en build/<arch>/test-dumps para revisarlos.
enable_testing()
file(GLOB VISOR_TEST_IMAGES CONFIGURE_DEPENDS
  ${CMAKE_SOURCE_DIR}/tests/images/*
  ${CMAKE_SOURCE_DIR}/fuzz/corpus/psd/*
  ${CMAKE_SOURCE_DIR}/fuzz/corpus/exif/*.jpg)
add_test(NAME dump_setup COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/test-dumps)
set_tests_properties(dump_setup PROPERTIES FIXTURES_SETUP dumps)
foreach(_image ${VISOR_TEST_IMAGES})
  get_filename_component(_name ${_image} NAME)
  add_test(NAME dump_${_name} COMMAND Visor --dump ${CMAKE_BINARY_DIR}/test-dumps/${_name}.png ${_image})
  set_tests_properties(dump_${_name} PROPERTIES FIXTURES_REQUIRED dumps TIMEOUT 60)
endforeach()

option(VISOR_FUZZ "Compilar los fuzzers" OFF)
if(VISOR_FUZZ)
  foreach(_fuzz IN ITEMS psd exif)
    add_executable(fuzz_${_fuzz} fuzz/fuzz_${_fuzz}.cpp src/decode/PsdDecoder.cpp src/decode/ColorManager.cpp src/decode/Parallel.cpp
                   src/decode/Exif.cpp)
    visor_defaults(fuzz_${_fuzz})
    target_compile_options(fuzz_${_fuzz} PRIVATE /fsanitize=address /fsanitize=fuzzer /Zi)
    target_link_options(fuzz_${_fuzz} PRIVATE /DEBUG /INCREMENTAL:NO)
    target_link_libraries(fuzz_${_fuzz} PRIVATE ${TURBOJPEG} lcms2::lcms2)
  endforeach()
  # Los decodificadores que corren dentro de Visor.exe, sin aislar.
  add_executable(fuzz_decode fuzz/fuzz_decode.cpp src/decode/AvifDecoder.cpp src/decode/JxlImageDecoder.cpp
                 src/decode/ColorManager.cpp src/decode/Exif.cpp src/decode/GifDecoder.cpp src/decode/JpegDecoder.cpp
                 src/decode/JpegSplit.cpp src/decode/Parallel.cpp src/decode/PngDecoder.cpp src/decode/WebpDecoder.cpp
                 src/decode/WicDecoder.cpp)
  visor_defaults(fuzz_decode)
  target_compile_options(fuzz_decode PRIVATE /fsanitize=address /fsanitize=fuzzer /Zi)
  # libjxl es estático y sin ASan: sin las anotaciones de contenedores, que exigen que todo el binario las tenga.
  target_compile_definitions(fuzz_decode PRIVATE _DISABLE_VECTOR_ANNOTATION _DISABLE_STRING_ANNOTATION
                             VISOR_FUZZ)  # umbrales bajos: el JPEG por franjas con archivos pequeños
  target_link_options(fuzz_decode PRIVATE /DEBUG /INCREMENTAL:NO)
  target_link_libraries(fuzz_decode PRIVATE ${TURBOJPEG} $<IF:$<TARGET_EXISTS:spng::spng>,spng::spng,spng::spng_static>
                        WIL::WIL WebP::webp WebP::webpdemux GIF::GIF lcms2::lcms2 avif libjxl windowscodecs propsys shlwapi)
endif()
