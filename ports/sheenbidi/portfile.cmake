# SheenBidi compilado para ocupar poco: /Gw deja fuera las tablas de Unicode que lunasvg no usa.
vcpkg_from_github(
  OUT_SOURCE_PATH SOURCE_PATH
  REPO Tehreer/SheenBidi
  REF "v${VERSION}"
  SHA512 67c8ef7bea9fc677fbb83601403b40bcc274842597df53a699fd5758f4f170ac5d1fc9a719d590da25f6a72769fe59a2a1cf57e54f0ef6859561bfb77c0c72c4
)
string(APPEND VCPKG_C_FLAGS " /Gy /Gw")
string(APPEND VCPKG_CXX_FLAGS " /Gy /Gw")
string(APPEND VCPKG_C_FLAGS_RELEASE " /O1")
string(APPEND VCPKG_CXX_FLAGS_RELEASE " /O1")

vcpkg_cmake_configure(SOURCE_PATH "${SOURCE_PATH}" OPTIONS -DSB_CONFIG_UNITY=ON)
vcpkg_cmake_install()
vcpkg_cmake_config_fixup(CONFIG_PATH lib/cmake/SheenBidi)
vcpkg_fixup_pkgconfig()
file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include")
vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/LICENSE")
