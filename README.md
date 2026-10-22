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

| Tecla / ratón | Acción |
|---|---|
| Rueda | Zoom en el cursor |
| Arrastrar | Paneo |
| Doble clic | Ajustar ↔ 100 % |
| `R` / `Shift+R` | Rotar vista 90° (no modifica el archivo) |
| `0` / `1` | Ajustar / 100 % |
| `+` / `-` | Zoom |
| `F` / `F11`, `Esc` | Pantalla completa |

## Benchmark

`Visor.exe --bench <archivo>` abre la imagen dos veces (en frío y en caliente), escribe los tiempos en stdout y sale:

```bash
cmd /c "build\x64\Release\Visor.exe --bench imagen.jpg | more"
```
