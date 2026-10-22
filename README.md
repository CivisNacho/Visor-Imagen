# Visor

Visor de imágenes para Windows 10/11 x64: C++20, Win32, Direct3D 11 + Direct2D, DirectComposition.
Plan completo y fases: ver el plan de implementación del proyecto.

## Compilar

Requisitos: Visual Studio 2022 Build Tools (C++), CMake ≥ 3.25 y vcpkg en `%VCPKG_ROOT%` o `%USERPROFILE%\vcpkg`.

```bash
cmake --preset x64
```

```bash
cmake --build --preset x64-release
```

Salida: `build/x64/Release/Visor.exe`.

## Uso

`Visor.exe [archivo]`, arrastrar y soltar, o Ctrl+O.

Formatos: JPEG (incl. CMYK), PNG, APNG, GIF, WebP, AVIF y JPEG XL (estáticos y animados), HEIC y
PSD/PSB, y vía WIC TIFF, BMP, ICO, JPEG XR y DDS. Se respeta la orientación EXIF (y `irot`/`imir` en AVIF) y los
perfiles ICC embebidos se convierten a sRGB con Little CMS (las imágenes sRGB van por el camino
rápido, sin conversión).

AVIF se convierte en la GPU desde los planos YUV de dav1d (8–12 bits, BT.601/709/2020, rango
limitado o completo) con un shader propio (`src/render/Yuv.hlsl`). El contenido HDR (PQ/HLG, gama
BT.2020 o P3) se lleva a SDR con la misma curva en AVIF y JPEG XL: blanco de referencia 203 nits,
rodilla al 75 % y pico de 1000 nits salvo que los metadatos digan otro.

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

### Decodificación aislada

PSD/PSB (parser propio) y HEIC (libheif + libde265, en DLL por ser LGPL) se decodifican en
`VisorDecode.exe`, un proceso aparte con token restringido de integridad baja, sin acceso a win32k,
sin código dinámico ni procesos hijo, y dentro de un job object (memoria acotada, sin UI, se cierra
con el visor). Recibe el archivo como handle duplicado y devuelve los píxeles en memoria compartida.
Si falla, se cuelga (60 s) o se cancela la carga, se termina y el visor muestra un error.

HEIC: imagen principal con rotación/espejo, rejillas y alfa auxiliar; color por perfil ICC o nclx
(Display P3 de iPhone, BT.2020). Los HEIC/HIF HDR de 10–12 bits (PQ/HLG) se llevan a SDR con la misma
curva que AVIF y JPEG XL. Las secuencias HEIF animadas muestran solo la imagen principal.

PSD: imagen compuesta de 1/8/16/32 bits en Bitmap, Gris, Indexado, RGB, CMYK, Multicanal, Duotono
y Lab, sin comprimir o RLE; si no hay compuesta real se usa la miniatura.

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

Al abrir un archivo se lista su carpeta (orden natural, como el Explorador) y se vigilan los cambios.
Las imágenes vecinas (±2) se precargan en VRAM: pasar a la siguiente cuesta un frame.

| Tecla / ratón | Acción |
|---|---|
| `→` `Espacio` `AvPág` / `←` `Retroceso` `RePág` | Imagen siguiente / anterior |
| `Inicio` / `Fin` | Primera / última imagen |
| Botones laterales del ratón | Anterior / siguiente |
| Rueda | Zoom en el cursor |
| Arrastrar | Paneo |
| Doble clic | Ajustar ↔ 100 % |
| `R` / `Shift+R` | Rotar vista 90° (no modifica el archivo) |
| `0` / `1` | Ajustar / 100 % |
| `+` / `-` | Zoom |
| `F` / `F11`, `Esc` | Pantalla completa |
| `I` | Panel de información (archivo, imagen y EXIF de la cámara) |
| `F1` / `H` | Atajos de teclado |
| `Supr` | Enviar a la papelera (recuperable; Ctrl+Z en el Explorador lo deshace) |

### Interfaz

La barra de título es propia: sobre Mica muestra el nombre, el formato, la posición y el zoom, y los
botones de acción (anterior/siguiente, girar, ajustar, papelera, información, atajos, pantalla
completa) van junto a minimizar, maximizar y cerrar, que siguen siendo los de Windows (con Snap
Layouts). El resto de la barra arrastra la ventana y el doble clic la maximiza. La imagen se dibuja
debajo. En pantalla completa la barra pasa a flotar sobre la imagen y se oculta sola.

Al mover el ratón aparece una tira de miniaturas de la carpeta; se oculta con un fundido tras 2 s
sin movimiento (en pantalla completa también el cursor). Las miniaturas se generan en segundo plano
a ≤ 256 px, con escalado DCT en JPEG y muestreo en PSD. El paso de una imagen a otra se hace con un
fundido breve (140 ms) y el zoom, el paneo y los giros se animan con suavidad.

Al abrir un archivo con Visor ya abierto, se muestra en esa ventana (instancia única); con
`--new-window` se abre otra. Si la imagen que se ve cambia en disco, se vuelve a cargar.

## Benchmark

`Visor.exe --bench <archivo>` mide el tiempo hasta la vista previa y hasta la imagen completa y, cuando
termina el prefetch, el paso a la siguiente imagen. Escribe los tiempos en stdout y sale:

```bash
cmd /c "build\x64\Release\Visor.exe --bench imagen.jpg | more"
```

## Fuzzing

Fuzzers con libFuzzer y AddressSanitizer de MSVC para el parser PSD y el lector EXIF:

```bash
cmake --preset x64-fuzz
```

```bash
cmake --build --preset x64-fuzz --target fuzz_psd fuzz_exif
```

Para ejecutarlos, la carpeta `VC\Tools\MSVC\<versión>\bin\Hostx64\x64` debe estar en el `PATH`
(runtime de ASan), p. ej. `build\fuzz\Release\fuzz_psd.exe -max_len=65536 corpus\psd`.

## Pruebas visuales

Con `--zoom Z` (p. ej. `--zoom 1` para el 100 %) el volcado se hace con ese zoom, centrado y con
todos los tiles visibles subidos. `--show-ui`, `--show-info` y `--show-help` muestran la interfaz
(esperando a que estén las miniaturas), el panel de información o los atajos. Con `--progressive` los tiles los sube el bucle normal de la
aplicación (8 por fotograma) y el volcado se hace al terminar, indicando cuántos fotogramas hicieron falta.

`--hdr` simula una pantalla HDR (blanco SDR de 200 nits y pico de 600, o el de `--display-peak N`):
el volcado muestra la salida recortada en el blanco SDR y el informe da el pico en nits. `--icc perfil.icc`
simula una pantalla con ese perfil. El informe de `--bench` incluye la pantalla detectada y las fases
del arranque.

`Visor.exe --dump salida.png <archivo>` dibuja la imagen fuera de pantalla (sin ventana visible ni
robar el foco), guarda el frame como PNG y sale. Sirve para pruebas de regresión visual.
