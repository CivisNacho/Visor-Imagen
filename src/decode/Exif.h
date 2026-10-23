#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

// Orientación EXIF (1–8) a partir de un bloque TIFF ("II*\0" o "MM\0*").
// Devuelve 1 (normal) si no hay etiqueta o los datos no son válidos.
uint8_t ExifOrientation(std::span<const uint8_t> tiff);

// Igual, pero acepta el prefijo "Exif\0\0" de los segmentos APP1 de JPEG y los chunks de WebP.
uint8_t ExifOrientationWithHeader(std::span<const uint8_t> data);

// Datos de captura para el panel de información.
struct ExifSummary {
    std::string make, model, lens;
    std::string dateTaken;  // "AAAA:MM:DD HH:MM:SS"
    double exposure = 0;    // segundos
    double fNumber = 0;
    double focal = 0;       // mm
    uint32_t iso = 0;
};

// Interpreta un bloque TIFF (IFD0 + IFD Exif). true si encontró algún dato útil.
bool ParseExif(std::span<const uint8_t> tiff, ExifSummary& out);

// Busca el bloque EXIF en un archivo de cualquier formato (JPEG, PNG, WebP, HEIC, AVIF, TIFF).
bool FindExif(std::span<const uint8_t> file, ExifSummary& out);
// Igual, sobre un archivo proyectado: un fallo de lectura de página (archivo truncado) es un error normal.
bool SafeFindExif(std::span<const uint8_t> file, ExifSummary& out);

// Imagen adicional de un JPEG con MPF (CIPA DC-007). Cada una es un JPEG completo.
struct MpfImage {
    std::span<const uint8_t> bytes;
    uint32_t type = 0;  // MP Type (24 bits): 0x010001/0x010002 vista previa grande, 0x02000x estéreo/panorama,
                        // 0 sin definir (p. ej. el gain map de los JPEG HDR de iPhone y Android)
};
constexpr uint32_t kMpfLargeThumbnailVga = 0x010001, kMpfLargeThumbnailFullHd = 0x010002;
// Las imágenes adicionales (sin la principal): la vista previa que guardan cámaras y móviles
// (~1600–1920 px), la segunda vista de un estéreo, el gain map HDR...
std::vector<MpfImage> MpfImages(std::span<const uint8_t> file);
