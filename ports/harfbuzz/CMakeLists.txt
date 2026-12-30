cmake_minimum_required(VERSION 3.21)
project(harfbuzz CXX)
set(CMAKE_CXX_STANDARD 17)
set(SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../src" CACHE PATH "Los archivos de HarfBuzz")

add_library(harfbuzz STATIC "${SOURCE_DIR}/harfbuzz.cc")
target_include_directories(harfbuzz PUBLIC "$<BUILD_INTERFACE:${SOURCE_DIR}>" "$<INSTALL_INTERFACE:include/harfbuzz>"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(harfbuzz PRIVATE HB_LEAN HB_CONFIG_OVERRIDE_H="visor-config.h")
if(MSVC)
  target_compile_options(harfbuzz PRIVATE /bigobj /utf-8 /GR- /Zc:threadSafeInit- $<$<CONFIG:Release>:/O1 /Gy /Gw>)
endif()

install(TARGETS harfbuzz EXPORT harfbuzzConfig)
install(EXPORT harfbuzzConfig NAMESPACE harfbuzz:: DESTINATION share/harfbuzz)
file(GLOB HEADERS "${SOURCE_DIR}/hb.h" "${SOURCE_DIR}/hb-*.h")
install(FILES ${HEADERS} DESTINATION include/harfbuzz)
