# El plutovg modificado que va dentro del fork de lunasvg: el mismo commit que en ports/lunasvg.
vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO CivisNacho/lunasvg-visor
    REF 399a0d36ba46915491d6deeb3bf6ed62930de06f
    SHA512 298e4d5ca2771ab1d22936f9ce3e6ff06ee5cc50944cf4fa4ff88eeab86f877bf145cec7a7488af80bb0ee885fe78bed07a8d513cf6df856a0b446dfd44c8834
    HEAD_REF visor
)
set(SOURCE_PATH "${SOURCE_PATH}/plutovg")

vcpkg_check_features(OUT_FEATURE_OPTIONS FEATURE_OPTIONS
    INVERTED_FEATURES
        font-face-cache        PLUTOVG_DISABLE_FONT_FACE_CACHE_LOAD
)

vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}"
    OPTIONS
        -DPLUTOVG_BUILD_EXAMPLES=OFF
        ${FEATURE_OPTIONS}
)
vcpkg_cmake_install()
vcpkg_copy_pdbs()
vcpkg_cmake_config_fixup(CONFIG_PATH lib/cmake/plutovg)
vcpkg_fixup_pkgconfig()

if(VCPKG_LIBRARY_LINKAGE STREQUAL "static")
    vcpkg_replace_string("${CURRENT_PACKAGES_DIR}/include/plutovg/plutovg.h" "defined(PLUTOVG_BUILD_STATIC)" "1")
endif()

file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include")

vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/LICENSE")
