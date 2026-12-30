# HarfBuzz solo con lo que usa lunasvg: colocar el texto y dibujar sus letras y emojis. Sin las tablas de Apple (AAT), los
# nombres, las matemáticas, los otros motores de fuentes ni el resto de bibliotecas (subset, raster, gpu...), y compilado
# para ocupar poco: una tercera parte del ejecutable que lo lleva dentro se iba en eso.
vcpkg_from_github(
  OUT_SOURCE_PATH SOURCE_PATH
  REPO harfbuzz/harfbuzz
  REF "${VERSION}"
  SHA512 46a7b6aca73bd3ff0d0559c63cbb17e1bcb004902916a75a37455812b5b1060fbe8332a557e0fc7e23e39bdb69570bf14fd9db86c278fe32a5cb0316c98a951e
  HEAD_REF master
)
file(COPY "${CMAKE_CURRENT_LIST_DIR}/CMakeLists.txt" "${CMAKE_CURRENT_LIST_DIR}/visor-config.h" DESTINATION "${SOURCE_PATH}/visor")

vcpkg_cmake_configure(SOURCE_PATH "${SOURCE_PATH}/visor")
vcpkg_cmake_install()
vcpkg_cmake_config_fixup(PACKAGE_NAME harfbuzz CONFIG_PATH share/harfbuzz)
file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include" "${CURRENT_PACKAGES_DIR}/debug/share")
vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/COPYING")
