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

Formatos: JPEG (incl. CMYK), PNG, APNG, GIF, WebP, AVIF y JPEG XL (estáticos y animados), y vía WIC
TIFF, BMP, ICO, JPEG XR y DDS. Se respeta la orientación EXIF (y `irot`/`imir` en AVIF) y los
perfiles ICC embebidos se convierten a sRGB con Little CMS (las imágenes sRGB van por el camino
rápido, sin conversión).

AVIF se convierte en la GPU desde los planos YUV de dav1d (8–12 bits, BT.601/709/2020, rango
limitado o completo) con un shader propio (`src/render/Yuv.hlsl`). El contenido HDR (PQ/HLG, gama
BT.2020 o P3) se lleva a SDR con la misma curva en AVIF y JPEG XL: blanco de referencia 203 nits,
rodilla al 75 % y pico de 1000 nits salvo que los metadatos digan otro.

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

`Visor.exe --dump salida.png <archivo>` dibuja la imagen fuera de pantalla (sin ventana visible ni
robar el foco), guarda el frame como PNG y sale. Sirve para pruebas de regresión visual.
