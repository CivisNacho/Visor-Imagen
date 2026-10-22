#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <stop_token>
#include <string_view>

struct ImageInfo {
    uint32_t width = 0;
    uint32_t height = 0;
    bool hasAlpha = false;
    const wchar_t* format = L"";
};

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
    // `denominator` es una potencia de 2 <= maxScaleDenominator().
    virtual bool decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) = 0;
};

// Elige el decodificador por la firma del archivo. nullptr si el formato no está soportado.
std::unique_ptr<IDecoder> CreateDecoder(std::span<const uint8_t> bytes);

// Extensiones que se listan al navegar por una carpeta (en minúsculas, sin punto).
bool IsSupportedExtension(std::wstring_view extension);

// Envoltorios que convierten un fallo de lectura del archivo proyectado
// (p. ej. truncado o en una unidad desconectada) en un error normal.
bool SafeReadInfo(IDecoder& decoder, ImageInfo& info);
bool SafeDecode(IDecoder& decoder, const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop);
