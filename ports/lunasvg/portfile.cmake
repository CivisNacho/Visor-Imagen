# El motor de SVG de Visor: un fork de lunasvg 3.5.0 (https://github.com/CivisNacho/lunasvg-visor, rama visor) con filtros,
# texto de cualquier escritura, animaciones y el HTML de los diagramas. Allí están los cambios, uno por commit, y los autores
# y licencias de cada parte (THIRD_PARTY.md). El plutovg modificado sale del mismo commit: al cambiarlo aquí hay que
# cambiarlo también en ports/plutovg.
vcpkg_from_github(
  OUT_SOURCE_PATH SOURCE_PATH
  REPO CivisNacho/lunasvg-visor
  REF 399a0d36ba46915491d6deeb3bf6ed62930de06f
  SHA512 298e4d5ca2771ab1d22936f9ce3e6ff06ee5cc50944cf4fa4ff88eeab86f877bf145cec7a7488af80bb0ee885fe78bed07a8d513cf6df856a0b446dfd44c8834
  HEAD_REF visor
)

vcpkg_cmake_configure(
  SOURCE_PATH "${SOURCE_PATH}"
  OPTIONS
    -DCMAKE_REQUIRE_FIND_PACKAGE_plutovg=1
    -DUSE_SYSTEM_PLUTOVG=ON
    -DLUNASVG_BUILD_EXAMPLES=OFF
)

vcpkg_cmake_install()
vcpkg_copy_pdbs()
vcpkg_cmake_config_fixup(CONFIG_PATH lib/cmake/lunasvg)
vcpkg_fixup_pkgconfig()

if(VCPKG_LIBRARY_LINKAGE STREQUAL "static")
  vcpkg_replace_string("${CURRENT_PACKAGES_DIR}/include/lunasvg/lunasvg.h" "defined(LUNASVG_BUILD_STATIC)" "1")
endif()

file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include")

vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/LICENSE")
