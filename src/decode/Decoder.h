#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <stop_token>
#include <string_view>

struct ImageInfo {
    uint32_t width = 0;   // tamaño almacenado, antes de aplicar la orientación
    uint32_t height = 0;
    bool hasAlpha = false;
    bool animated = false;
    bool truncatedAnimation = false;  // lo marca el scheduler al alcanzar el límite de memoria
    uint8_t orientation = 1;  // EXIF 1–8; se aplica en la vista, nunca a los píxeles
    const wchar_t* format = L"";
};

enum class FrameResult { Frame, End, Error };

// Destino de la decodificación: BGRA8 premultiplicado, normalmente la textura staging mapeada.
// Es memoria write-combined: los decodificadores solo deben escribir en ella, de forma secuencial.
struct DecodeTarget {
    uint8_t* data;
    uint32_t pitch;
};

// Tamaño de un lado decodificado a escala 1/denominator (redondeo hacia arriba, como libjpeg).
inline uint32_t ScaledSize(uint32_t size, uint32_t denominator) {
    return (size + denominator - 1) / denominator;
}

class IDecoder {
public:
    virtual ~IDecoder() = default;
    virtual bool readInfo(ImageInfo& info) = 0;
    // Mayor denominador de escala que el formato decodifica sin coste extra (1 = solo tamaño completo).
    virtual uint32_t maxScaleDenominator() const { return 1; }
    // `denominator` es una potencia de 2 <= maxScaleDenominator(). En animaciones, el primer fotograma.
    virtual bool decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) = 0;
    // Solo si info.animated: el siguiente fotograma (empezando por el primero), ya compuesto
    // sobre el lienzo completo. Las animaciones se decodifican solo por esta vía.
    virtual FrameResult decodeNextFrame(const DecodeTarget&, uint32_t& /*delayMs*/, const std::stop_token&) {
        return FrameResult::End;
    }
};

// Retardo de fotograma como lo tratan los navegadores: valores <= 10 ms se reproducen a 100 ms.
inline uint32_t NormalizeFrameDelay(uint32_t ms) {
    return ms <= 10 ? 100 : ms;
}

// Elige el decodificador por la firma del archivo. nullptr si el formato no está soportado.
std::unique_ptr<IDecoder> CreateDecoder(std::span<const uint8_t> bytes);

// Extensiones que se listan al navegar por una carpeta (en minúsculas, sin punto).
bool IsSupportedExtension(std::wstring_view extension);

// Envoltorios que convierten un fallo de lectura del archivo proyectado
// (p. ej. truncado o en una unidad desconectada) en un error normal.
bool SafeReadInfo(IDecoder& decoder, ImageInfo& info);
bool SafeDecode(IDecoder& decoder, const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop);
FrameResult SafeDecodeNextFrame(IDecoder& decoder, const DecodeTarget& target, uint32_t& delayMs,
                                const std::stop_token& stop);
