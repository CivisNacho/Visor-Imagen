#pragma once

// Mensajes entre Visor.exe y el proceso aislado VisorDecode.exe (named pipe, tamaño fijo).
//   Open:   el visor duplica el handle del archivo en el hijo; el hijo crea el decodificador
//           y responde con la información de la imagen.
//   Decode: el visor crea una sección compartida de width·height·4 bytes y la duplica en el hijo;
//           el hijo decodifica BGRA8 premultiplicado en ella y responde.

#include <cstdint>

inline constexpr uint32_t kHostMagic = 0x56534448;  // "VSDH"

enum class HostOp : uint32_t { Open = 1, Decode = 2 };

// Los nombres de formato viajan como código: ImageInfo::format debe apuntar a literales.
enum class HostFormat : uint32_t { Unknown, Psd, Psb, PsdThumbnail, Heic };

struct HostRequest {
    uint32_t magic = kHostMagic;
    HostOp op = HostOp::Open;
    uint64_t handle = 0;  // valor del handle ya duplicado en el hijo
    uint32_t denominator = 1;
    uint32_t pitch = 0;
};

struct HostReply {
    uint32_t magic = kHostMagic;
    uint32_t ok = 0;
    uint32_t width = 0, height = 0;
    uint32_t maxScaleDenominator = 1;
    HostFormat format = HostFormat::Unknown;
    uint8_t hasAlpha = 0, orientation = 1, hdr = 0, reserved = 0;
};
