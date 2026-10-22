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
y Lab, sin comprimir o RLE; si no hay compuesta real se usa la miniatura. Los PSB de más de 16384 px
se muestran reducidos hasta que llegue el teselado (fase 6).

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

`Visor.exe --dump salida.png <archivo>` dibuja la imagen fuera de pantalla (sin ventana visible ni
robar el foco), guarda el frame como PNG y sale. Sirve para pruebas de regresión visual.
