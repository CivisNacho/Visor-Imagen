# lunasvg con filtros SVG (<filter>: desenfoques, sombras, matrices de color, iluminación, mezcla...), que la versión
# publicada no tiene. El parche parte de https://github.com/sammycage/lunasvg/pull/263 (Randalphwa), con el cálculo de
# los píxeles rehecho según la especificación. Además no lee archivos externos: un dibujo solo usa lo que lleva dentro.
# El segundo parche acepta los valores de reserva de las variables CSS, var(--color, #ccc), y otros prefijos que xlink:href.
# El tercero corrige un bucle infinito con :first-of-type y :last-of-type, y que los comentarios XML se dibujasen como texto.
# El cuarto da a los textos todo el estilo de su contorno (trazo discontinuo, uniones, remates) y cierra el de cada letra.
# El quinto añade lo que usan los SVG de la web y de los programas de dibujo: <switch>, mix-blend-mode, transform y filter
# de CSS, entidades, SVG dentro de SVG, texto en curvas y otras fuentes para los caracteres que falten en la pedida.
# El sexto coloca el texto con HarfBuzz y SheenBidi (árabe, hebreo, escrituras de la India, emojis en color) y añade el HTML
# de <foreignObject>, que es donde ponen sus textos Mermaid y draw.io, las animaciones (Document::setTime), la
# función que lee las imágenes WebP y AVIF, las variables CSS que define el archivo y las formas de clip-path.
# Completa además lo que faltaba en pinturas (context-fill, linearRGB, mask-mode), filtros de objetos girados, unidades de
# la fuente y de la ventana, y texto: versalitas y ajustes de la fuente, vertical, curvas y efectos en parte de él.
# Y las animaciones que empiezan al pulsar (Document::click), los colores según el tema, las máscaras con degradados, las
# fuentes incluidas en el archivo, y las sombras y subrayados del texto.
# También acota lo que un archivo malintencionado podía alargar sin fin.
vcpkg_from_github(
  OUT_SOURCE_PATH SOURCE_PATH
  REPO sammycage/lunasvg
  REF "v${VERSION}"
  SHA512 62cf1433f4d158008ab07c9b6a83dca2322e1adf97a7f30a2021be5610af7b28e2ed54c75292fb382a3dcc6205f0e7b8d815b8a59aa11843a059883203d191c1
  HEAD_REF master
  PATCHES
    0001-filtros-svg.patch
    0002-variables-y-prefijos.patch
    0003-css-y-comentarios.patch
    0004-trazo-del-texto.patch
    0005-compatibilidad.patch
    0006-textos-html-y-webp.patch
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
