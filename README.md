# Visor

Un visor de imágenes para Windows 10 y 11, rápido y ligero. Abre al instante, pasa de una imagen a otra sin tirones y
enseña los formatos de hoy, con sus colores y su HDR.

- **Muchos formatos:** JPEG, PNG, GIF, WebP, AVIF, JPEG XL, HEIC, PSD, SVG, TIFF y más, también los animados.
- **Rápido:** decodifica en varios hilos, dibuja con la GPU y precarga las imágenes vecinas.
- **SVG de verdad:** nítido a cualquier zoom, con texto en cualquier escritura, filtros y animaciones.
- **Color fiel:** perfiles ICC, el perfil de la pantalla y salida HDR.
- **Imágenes gigantes:** hasta un gigapíxel.
- **Seguro:** los formatos más delicados se abren en un proceso aislado. Solo se conecta a Internet para buscar
  actualizaciones, una vez al mes, y se puede desactivar.
- **En diez idiomas,** con tema claro y oscuro.

## Descargar

En [Releases](https://github.com/CivisNacho/Visor-Imagen/releases/latest) está el instalador para Windows de 64 bits. No
pide permisos de administrador. No está firmado, así que Windows puede avisar al abrirlo: «Más información» > «Ejecutar de
todas formas».

Una vez al mes, Visor mira si hay una versión nueva y, si la hay, ofrece instalarla con un clic. Se desactiva en la ayuda
(`F1`), donde también se puede buscar a mano.

## Uso

`Visor.exe [archivo]`, arrastrar y soltar, o Ctrl+O.

Idioma de la interfaz: el de visualización de Windows, si es español, inglés, francés, alemán, italiano, portugués,
chino tradicional o simplificado, japonés o hindi (en cualquier otro, inglés). Para forzarlo:
`Visor.exe --lang en [archivo]` (`es`, `en`, `fr`, `de`, `it`, `pt`, `zh-Hant`, `zh-Hans`, `ja`, `hi`).
Los textos están en `src/i18n/Strings.def`: una línea por texto y una columna por idioma.

### Atajos

| Tecla / ratón | Acción |
|---|---|
| `→` `Espacio` `AvPág` / `←` `Retroceso` `RePág` | Imagen siguiente / anterior |
| `Inicio` / `Fin` | Primera / última imagen |
| Botones laterales del ratón | Anterior / siguiente |
| Rueda | Zoom en el cursor |
| Arrastrar | Paneo |
| Doble clic | Ajustar ↔ 100 % |
| `R` | Rotar vista 90° a la derecha (no modifica el archivo) |
| `0` / `1` | Ajustar / 100 % |
| `+` / `-` | Zoom |
| `F` / `F11`, `Esc` | Pantalla completa |
| `I` | Panel de información (archivo, imagen y EXIF de la cámara) |
| `F1` / `H` | Atajos de teclado |
| `Supr` | Enviar a la papelera (recuperable; Ctrl+Z en el Explorador lo deshace) |

### Visor predeterminado

```bash
Visor.exe --register
```

Registra Visor para el usuario actual (HKCU, sin administrador) como aplicación de imágenes: un
ProgID por formato, «Abrir con» y `RegisteredApplications`. Windows no permite que una aplicación se
ponga como predeterminada por su cuenta, así que a continuación se abre Configuración > Aplicaciones
predeterminadas > Visor, donde se elige para cada formato (o «Establecer valor predeterminado»).
Si se mueve `Visor.exe`, al abrirlo desde la nueva ruta se actualiza el registro. `--unregister` lo
borra todo.

## Compilar

Requisitos: Visual Studio 2022 Build Tools (C++), CMake ≥ 3.25 y vcpkg en `%VCPKG_ROOT%` o `%USERPROFILE%\vcpkg`.

```bash
cmake --preset x64
```

```bash
cmake --build --preset x64-release
```

Salida: `build/x64/Release/Visor.exe`.

### Instalador

`packaging\make-setup.ps1` genera `build\setup\VisorSetup-<versión>-x64.exe`: un solo archivo que instala Visor en
`%LOCALAPPDATA%\Programs\Visor` para el usuario actual, sin administrador, con acceso en el menú Inicio y entrada en
Aplicaciones instaladas. Tiene dos casillas: usarlo como visor predeterminado (registra los formatos y abre
Configuración, donde hay que confirmarlo) y permitir que se ejecute en segundo plano (`--startup on`). Al reinstalar,
las casillas empiezan como esté configurado y la copia anterior se sustituye; si algo falla, se conserva.

Sin ventanas: `VisorSetup.exe /silent [/default] [/background]` y `VisorUninstall.exe /silent`. No está firmado, así
que SmartScreen avisa si se descarga de Internet. El código está en `src/setup`.

### Actualizaciones

El código está en `src/update`. Como mucho una vez cada 30 días, con la imagen ya en pantalla, la copia instalada descarga
`VisorUpdate-<arquitectura>.txt` de la última release: versión, tamaño y SHA-256 del instalador, con una firma ECDSA P-256
que se comprueba con la clave pública compilada en Visor. No envía ningún dato (GitHub ve la dirección IP, como en
cualquier descarga). Al pulsar «Actualizar» baja el instalador, lo comprueba y lo ejecuta con `/update`, que cierra Visor,
cambia la copia, conserva la configuración y vuelve a abrir la imagen. El paquete MSIX y las compilaciones sueltas no buscan
actualizaciones.

- **Una sola vez:** `packaging\make-update-key.ps1` crea la clave. La privada queda en `%USERPROFILE%\.visor` (guarda una
  copia: sin ella no se pueden publicar más actualizaciones) y la pública, en `packaging\update-key.pub`, va al repositorio.
- **En cada versión:** sube `VISOR_VERSION`, ejecuta `packaging\make-setup.ps1` y adjunta a la release `v<versión>` los dos
  archivos que genera, el instalador y `VisorUpdate-x64.txt`.

## Formatos

JPEG (incl. CMYK), PNG, APNG, GIF, WebP, AVIF y JPEG XL (estáticos y animados), HEIC,
PSD/PSB, SVG y SVGZ, y vía WIC TIFF, BMP, ICO, JPEG XR y DDS (los TIFF que WIC no abre, como YCbCr sin comprimir,
CIELAB o de 2–7 bits, pasan a libtiff). Se respeta la orientación EXIF (y `irot`/`imir` en AVIF) y los
perfiles ICC embebidos se convierten a sRGB con Little CMS (las imágenes sRGB van por el camino
rápido, sin conversión).

AVIF se convierte en la GPU desde los planos YUV de dav1d (8–12 bits, BT.601/709/2020, rango
limitado o completo) con un shader propio (`src/render/Yuv.hlsl`). El contenido HDR (PQ/HLG, gama
BT.2020 o P3) se lleva a SDR con la misma curva en AVIF y JPEG XL: blanco de referencia 203 nits,
rodilla al 75 % y pico de 1000 nits salvo que los metadatos digan otro.

## Cómo funciona

### Carpeta y vecinas

Al abrir un archivo se lista su carpeta (orden natural, como el Explorador) y se vigilan los cambios.
Las imágenes vecinas (±2) se precargan en VRAM: pasar a la siguiente cuesta un frame.

### Color y HDR

En una pantalla con HDR activado, la salida es scRGB en float 16. Las imágenes HDR (AVIF, JPEG XL y HEIC con
PQ/HLG) se decodifican en float 16 sin tone-mapping. El contenido SDR y el blanco de referencia HDR
(203 nits) se muestran al nivel de «brillo del contenido SDR» de Windows, y solo las luces que superan
el pico de la pantalla se comprimen, con la misma curva. Si la ventana pasa a otra pantalla o cambia el
modo HDR, se adapta sola.

En SDR, si la pantalla tiene un perfil ICC que no es sRGB y Windows no gestiona ya el color (gestión
automática del color), la salida pasa por una LUT 3D sRGB → perfil (Little CMS, colorimétrico relativo).

### Arranque

El dispositivo D3D11 (100–200 ms en el driver) se crea en otro hilo mientras se muestra la ventana y
empieza a decodificarse la primera imagen, que mientras tanto se escribe en RAM y se copia a la
textura al final. La ventana es visible a los ~85 ms de lanzar el proceso.

### Visor residente

`Visor.exe --resident` arranca oculto, con la ventana, el dispositivo gráfico y los shaders ya creados. Al abrir una
imagen, el `Visor.exe` que lanza el Explorador le pasa la ruta (`WM_COPYDATA`) y termina; al cerrar la ventana, el
residente suelta la imagen, la carpeta y los procesos aislados, y vuelve a ocultarse. Si ya está mostrando una imagen,
la siguiente se abre en su propio proceso, como sin residente. Solo atiende a su mismo ejecutable (la misma ruta).

Oculto tiene prioridad de memoria muy baja y EcoQoS: si falta RAM, Windows le retira sus páginas antes que a los demás,
sin cerrarlo. `Visor.exe --resident-exit` lo termina (o, si muestra una imagen, al cerrarla).

`Visor.exe --startup on` lo pone en marcha y lo inicia con Windows (clave `Run` del usuario actual, sin administrador);
`Visor.exe --startup off` lo termina y deja de iniciarlo. No tiene icono en la bandeja: se ve en el Administrador de
tareas, en los procesos en segundo plano. También se puede desactivar en Configuración > Aplicaciones > Inicio o en el
Administrador de tareas. No está disponible en el paquete MSIX. `--unregister` también lo quita.

`tools\residente.ps1 <imágenes>` compara abrir cada imagen con y sin residente, y tras quitarle toda la RAM.

### Decodificación aislada

PSD/PSB (parser propio), HEIC (libheif + libde265, en DLL por ser LGPL), SVG (lunasvg-visor) y los TIFF que
WIC rechaza (libtiff, primera página) se decodifican en
`VisorDecode.exe`, un proceso aparte con token restringido de integridad baja, sin acceso a win32k,
sin código dinámico ni procesos hijo, y dentro de un job object (memoria acotada, sin UI, se cierra
con el visor). Recibe el archivo como handle duplicado y devuelve los píxeles en memoria compartida.
Si falla, se termina y el visor muestra un error; si se cuelga, se termina al pasar a otra imagen o cerrar el visor.

HEIC: imagen principal con rotación/espejo, rejillas y alfa auxiliar; color por perfil ICC o nclx
(Display P3 de iPhone, BT.2020). Los HEIC/HIF HDR de 10–12 bits (PQ/HLG) se llevan a SDR con la misma
curva que AVIF y JPEG XL. Las secuencias HEIF animadas muestran solo la imagen principal.

PSD: imagen compuesta de 1/8/16/32 bits en Bitmap, Gris, Indexado, RGB, CMYK, Multicanal, Duotono
y Lab, sin comprimir o RLE; si no hay compuesta real se usa la miniatura.

### SVG

Los dibuja en el proceso aislado, con las fuentes de Windows, [lunasvg-visor](https://github.com/CivisNacho/lunasvg-visor): fork de [lunasvg](https://github.com/sammycage/lunasvg), con su PlutoVG también modificado. La versión publicada no
tiene filtros: los del fork (desenfoques, sombras, matrices de color, iluminación, mezcla, turbulencia...) parten de la
[PR 263](https://github.com/sammycage/lunasvg/pull/263) de Randalphwa, con el cálculo de los píxeles rehecho según la
especificación y comparado con Chromium. `ports/lunasvg` y `ports/plutovg` apuntan al mismo commit del fork.

Se dibuja entero al tamaño de la pantalla y, en cuanto se elige otro zoom, la zona visible otra vez a la
escala exacta (`DecodeKind::Detail`), así que se ve nítido hasta el 6400 %. Mientras llega se ve lo que había, ampliado. Al
ajustar llena la ventana aunque su tamaño natural sea pequeño. Si el dibujo no se vería en el
fondo del visor se le pone una hoja debajo: blanca a los oscuros en el tema oscuro, y oscura a los claros en el tema claro.
Los diagramas hechos para fondo oscuro (cajas oscuras con texto claro y líneas pálidas) se quedan sobre el oscuro; si en
la versión diminuta con la que se decide apenas hay líneas, se mira otra cuatro veces mayor.

El fork añade además lo que usan los programas de dibujo y la web: `<switch>`, `mix-blend-mode`, `transform`, `filter` y
variables de CSS, recortes con formas (`clip-path: circle()`), entidades, SVG dentro de SVG, imágenes WebP, rellenos
heredados (`context-fill`), máscaras (`mask-mode`, `mask-image` con degradados), degradados en `linearRGB`, trazos que no
escalan (`vector-effect`) y las unidades que dependen de la fuente o de la ventana.
Los filtros de lo que está girado se calculan sobre sus propios ejes, como en Chromium.

El texto puede ir en curvas (por los dos lados), en vertical, con versalitas y otros ajustes de la fuente
(`font-variant`, `font-feature-settings`), con sombras y subrayados de cualquier estilo, y con filtros, máscaras u opacidad
solo en una parte. Lo colocan HarfBuzz y SheenBidi, así que el árabe, el hebreo y las escrituras de la India salen con sus
letras unidas y en su orden, y los emojis, en color. Se usan las fuentes incluidas en el propio SVG (TTF, WOFF y WOFF2), y lo
que falte en la pedida se busca en las demás de Windows.
El fork corrige también los trazos con una escala distinta en cada eje.

También se dibuja el HTML incrustado (`<foreignObject>`), que es donde ponen sus textos Mermaid y draw.io: párrafos, listas,
tablas (con celdas que ocupan varias columnas o filas), cajas flexibles (`flex`) y con posición, bordes, sombras, fondos
(también los degradados cónicos que guarda así Figma) e imágenes. No es un navegador, ni pretende serlo: solo lo que aparece
en imágenes reales. No hay formularios, barras de desplazamiento, rejillas (`grid`), flotantes, columnas, fórmulas MathML ni
HTML en vertical.

Las animaciones se reproducen, tanto las de SVG (`<animate>`, `<animateTransform>`, `<animateMotion>`, `<set>`) como las de
CSS (`@keyframes`, `offset-path`). Cada fotograma es otra petición al proceso aislado, que conserva el documento abierto: se
pide el del instante en que se va a ver y, si uno tarda más que un refresco, se saltan los que hagan falta en lugar de ir
más despacio. Las que acaban dejan de gastar. Las que empiezan al pulsar (`begin="boton.click"`) empiezan al pulsar sobre la
imagen: con cada petición van los clics que ha habido, y el proceso aislado los repite en su instante.

Las imágenes incluidas en el propio SVG pueden ser PNG, JPEG, GIF, BMP, WebP, AVIF u otro SVG. Las WebP y AVIF las
decodifica `Visor.exe` por encargo del proceso aislado, que así no lleva esos códecs.

No se admiten los scripts, que tampoco ejecuta un navegador cuando el SVG es una imagen, ni los archivos externos
enlazados. Los colores que dependen del tema (`light-dark()`, `prefers-color-scheme`) siguen el de Visor, también si cambia
con la imagen abierta.

### Imágenes gigantes

Las imágenes de más de 16384 px de lado o de más de 100 MP (hasta 1 gigapíxel) se teselan: se
decodifican en RAM (una sección del archivo de paginación; el proceso aislado escribe en ella
directamente) y se genera una pirámide de reducciones 2×2. La GPU recibe una vista general de
≤ 2048 px y, según el zoom, los tiles de 512 px visibles del nivel adecuado, con 2 px de borde
para que no haya costuras. Se suben 8 tiles por fotograma (los que faltan muestran la vista
general mientras llegan) y se guardan hasta 160 en una caché LRU (~170 MB de VRAM). Mientras se
decodifica la imagen completa se ve una vista previa reducida (JPEG por escalado DCT, PSD por muestreo).
Las imágenes gigantes no se precargan como vecinas (se decodifican al llegar a ellas) y, al dejar
de ser la actual, su memoria puede liberarse.

Los JPEG de cámaras y móviles suelen traer una segunda imagen de ~1600–1920 px (MPF, CIPA DC-007):
si tiene el mismo encuadre, sirve de vista previa en unos milisegundos mientras se decodifica la
completa (en 24 MP, ~100 ms frente a ~180 ms). Solo valen las marcadas como vista previa grande
(MP Type 0x010001/0x010002) en color: se ignoran las previas con otra proporción (bandas negras), la
segunda vista de los estéreo y el gain map en grises de los JPEG HDR de iPhone y Android (Ultra HDR).

### Interfaz

Sigue el modo claro u oscuro de las aplicaciones de Windows, también a pantalla completa, y cambia al momento si se
cambia en Configuración. Los colores de cada tema están en `UiTheme` (`src/ui/Overlay.h`).

La barra de título es propia: sobre Mica muestra el nombre del archivo y, a la izquierda, los botones
de girar, ajustar ↔ 100 % e información; minimizar, maximizar y cerrar siguen siendo los de Windows
(con Snap Layouts). El resto de la barra arrastra la ventana y el doble clic la maximiza. Debajo de la
imagen, una barra inferior muestra el formato, el tamaño y la posición en la carpeta, el control
deslizante de zoom (100 % en el centro, escala logarítmica) y el botón de pantalla completa. Al
acercar el ratón a los lados de la imagen aparecen las flechas de anterior/siguiente.

En pantalla completa las barras flotan sobre la imagen y se ocultan con un fundido tras 2 s sin mover
el ratón (también el cursor). El paso de una imagen a otra se hace con un fundido breve (140 ms) y el
zoom, el paneo y los giros se animan con suavidad.

Cada archivo que se abre tiene su propia ventana, independiente y en cascada. Si la imagen que se ve cambia en disco, se vuelve a cargar.

## Benchmark

`Visor.exe --bench <archivo>` mide el tiempo hasta la vista previa y hasta la imagen completa y, cuando
termina el prefetch, el paso a la siguiente imagen. Escribe los tiempos en stdout y sale:

```bash
cmd /c "build\x64\Release\Visor.exe --bench imagen.jpg | more"
```

## Perfilado

El preset `x64-profile` compila lo mismo que Release (optimizado, con LTCG) más los símbolos (`.pdb`) y los
marcadores ETW de cada fase (`src/app/Trace.h`): abrir, decodificar, subir, dibujar, presentar, y las llamadas al
proceso aislado. En las demás compilaciones los marcadores no generan código. Usa las dependencias de `build/x64`.

```bash
cmake --preset x64-profile
```

```bash
cmake --build --preset x64-profile
```

`tools/perfil.ps1` graba una traza por escenario (`arranque`, `formatos`, `rafaga`, `memoria` y, si se pide,
`manual`) en `build/perfil/<fecha>`, con un resumen de la duración de cada fase. Exige una consola de
administrador; las trazas se abren con Windows Performance Analyzer (Windows ADK).

```powershell
.\tools\perfil.ps1 -Carpeta C:\ruta\a\tus\imagenes
```

Con `-SoloMarcadores` graba únicamente las fases, sin administrador ni WPA (el usuario debe pertenecer al grupo
«Usuarios del registro de rendimiento»). `-Resumen archivo.etl` repite el resumen de una traza `.marcas.etl`.

## Fuzzing

Fuzzers con libFuzzer y AddressSanitizer de MSVC para el parser PSD, el lector EXIF y los decodificadores que
corren dentro de Visor.exe sin aislar (`fuzz_decode`: JPEG, PNG/APNG, GIF, WebP, AVIF, JPEG XL y WIC):

```bash
cmake --preset x64-fuzz
```

```bash
cmake --build --preset x64-fuzz --target fuzz_psd fuzz_exif fuzz_decode
```

Para ejecutarlos, la carpeta `VC\Tools\MSVC\<versión>\bin\Hostx64\x64` debe estar en el `PATH`
(runtime de ASan), p. ej. `build\fuzz\Release\fuzz_psd.exe -max_len=65536 corpus\psd`. En `fuzz\regressions`
quedan los archivos que encontraron fallos, para repetirlos con el fuzzer que corresponda.

## Pruebas visuales

Con `--zoom Z` (p. ej. `--zoom 1` para el 100 %) el volcado se hace con ese zoom, centrado y con todos los
tiles visibles subidos. `--show-ui`, `--show-info` y `--show-help` muestran la interfaz, el panel de
información o los atajos. `--theme light` y `--theme dark` fijan el tema, y `--theme-switch` cambia al otro
antes del volcado, con la ventana ya dibujada (con `--ui-frames 1`, también la interfaz). Con `--progressive`
los tiles los sube el bucle normal de la aplicación (8 por fotograma) y el volcado se hace al terminar,
indicando cuántos fotogramas hicieron falta.

`--hdr` simula una pantalla HDR (blanco SDR de 200 nits y pico de 600, o el de `--display-peak N`):
el volcado muestra la salida recortada en el blanco SDR y el informe da el pico en nits. `--icc perfil.icc`
simula una pantalla con ese perfil. El informe de `--bench` incluye la pantalla detectada y las fases
del arranque.

`Visor.exe --dump salida.png <archivo>` dibuja la imagen fuera de pantalla (sin ventana visible ni
robar el foco), guarda el frame como PNG y sale. Sirve para pruebas de regresión visual.

Las pruebas de humo hacen eso con cada imagen de `tests/images` y de los corpus de fuzzing (el
proceso debe terminar bien; los PNG quedan en `build\x64\test-dumps`):

```bash
ctest --preset x64
```

## Licencia y créditos

El código de Visor tiene licencia [MIT](LICENSE).

Visor usa bibliotecas de otros autores; la lista y sus licencias están en [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt).
El motor de SVG, [lunasvg-visor](https://github.com/CivisNacho/lunasvg-visor), es un fork de
[LunaSVG](https://github.com/sammycage/lunasvg), de Samuel Ugochukwu.
