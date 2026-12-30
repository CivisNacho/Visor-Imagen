#pragma once

// Mensajes entre Visor.exe y el proceso aislado VisorDecode.exe (named pipe, tamaño fijo).
//   Open:   el visor duplica el handle del archivo en el hijo; el hijo crea el decodificador
//           y responde con la información de la imagen.
//   Decode: el visor crea una sección compartida (width·height·4 bytes, u ·8 en Rgba16F) y la duplica
//           en el hijo; el hijo decodifica en ella en el formato pedido y responde.
//   Region: como Decode, pero dibuja una zona de una imagen vectorial a la escala pedida (VectorRegion). Tras la petición van
//           sus `clicks` (VectorRegion::Click), si los hay.
// Un SVG puede llevar dentro imágenes WebP o AVIF, que decodifica el visor. Al encontrar una, el hijo contesta con su
// tamaño (HostReply::imageBytes) en vez de con el resultado; el visor le manda una sección donde copiarla (Image) y,
// cuando la tiene, otra con sus píxeles. Después, el hijo sigue con lo que hacía y termina contestando.

#include <cstdint>

inline constexpr uint32_t kHostMagic = 0x56534448;  // "VSDH"

enum class HostOp : uint32_t { Open = 1, Decode = 2, Region = 3, Image = 4 };

// Los nombres de formato viajan como código: ImageInfo::format debe apuntar a literales.
enum class HostFormat : uint32_t { Unknown, Psd, Psb, PsdThumbnail, Heic, Tiff, Svg };

struct HostRequest {
    uint32_t magic = kHostMagic;
    HostOp op = HostOp::Open;
    uint64_t handle = 0;  // valor del handle ya duplicado en el hijo
    uint32_t denominator = 1;
    uint32_t pitch = 0;
    uint32_t pixelFormat = 0;  // PixelFormat
    uint32_t width = 0, height = 0;  // Region, Image
    double x = 0, y = 0, scaleX = 1, scaleY = 1, time = 0;
    uint32_t orientation = 1;  // Image: la de EXIF
    uint32_t clicks = 0;       // Region: cuántos van detrás
    uint32_t dark = 0;         // Open: se va a ver en el modo oscuro
};

struct HostReply {
    uint32_t magic = kHostMagic;
    uint32_t ok = 0;
    uint32_t width = 0, height = 0;
    uint32_t maxScaleDenominator = 1;
    HostFormat format = HostFormat::Unknown;
    uint8_t hasAlpha = 0, orientation = 1, hdr = 0, hdrOutput = 0;  // hdrOutput: admite Rgba16F
    float peakNits = 0;
    uint8_t vector = 0, paperOnDark = 0, paperOnLight = 0, themed = 0;
    uint8_t animated = 0;  // Open: tiene animaciones; Region: siguen después de ese momento
    uint64_t imageBytes = 0;  // no es una respuesta: falta una imagen de este tamaño
};
