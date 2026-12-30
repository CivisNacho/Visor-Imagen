#pragma once

// Mensajes entre Visor.exe y el proceso aislado VisorDecode.exe (named pipe, tamaño fijo).
//   Open:   el visor duplica el handle del archivo en el hijo; el hijo crea el decodificador
//           y responde con la información de la imagen.
//   Decode: el visor crea una sección compartida (width·height·4 bytes, u ·8 en Rgba16F) y la duplica
//           en el hijo; el hijo decodifica en ella en el formato pedido y responde.
//   Region: como Decode, pero dibuja una zona de una imagen vectorial a la escala pedida (VectorRegion).

#include <cstdint>

inline constexpr uint32_t kHostMagic = 0x56534448;  // "VSDH"

enum class HostOp : uint32_t { Open = 1, Decode = 2, Region = 3 };

// Los nombres de formato viajan como código: ImageInfo::format debe apuntar a literales.
enum class HostFormat : uint32_t { Unknown, Psd, Psb, PsdThumbnail, Heic, Tiff, Svg };

struct HostRequest {
    uint32_t magic = kHostMagic;
    HostOp op = HostOp::Open;
    uint64_t handle = 0;  // valor del handle ya duplicado en el hijo
    uint32_t denominator = 1;
    uint32_t pitch = 0;
    uint32_t pixelFormat = 0;  // PixelFormat
    uint32_t width = 0, height = 0;  // Region
    double x = 0, y = 0, scaleX = 1, scaleY = 1;
};

struct HostReply {
    uint32_t magic = kHostMagic;
    uint32_t ok = 0;
    uint32_t width = 0, height = 0;
    uint32_t maxScaleDenominator = 1;
    HostFormat format = HostFormat::Unknown;
    uint8_t hasAlpha = 0, orientation = 1, hdr = 0, hdrOutput = 0;  // hdrOutput: admite Rgba16F
    float peakNits = 0;
    uint8_t vector = 0, paperOnDark = 0, paperOnLight = 0;
};
