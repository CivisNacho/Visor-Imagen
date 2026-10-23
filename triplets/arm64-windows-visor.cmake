# Como arm64-windows-static-md, salvo libheif y libde265 (LGPL-3.0), que se enlazan como DLL:
# así pueden sustituirse sin recompilar Visor. Solo las carga el proceso aislado VisorDecode.exe.
set(VCPKG_TARGET_ARCHITECTURE arm64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)
if(PORT MATCHES "^(libheif|libde265)$")
  set(VCPKG_LIBRARY_LINKAGE dynamic)
endif()
