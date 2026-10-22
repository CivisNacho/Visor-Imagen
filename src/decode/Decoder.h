#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <stop_token>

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

class IDecoder {
public:
    virtual ~IDecoder() = default;
    virtual bool readInfo(ImageInfo& info) = 0;
    virtual bool decode(const DecodeTarget& target, const std::stop_token& stop) = 0;
};

// Elige el decodificador por la firma del archivo. nullptr si el formato no está soportado.
std::unique_ptr<IDecoder> CreateDecoder(std::span<const uint8_t> bytes);

// Envoltorios que convierten un fallo de lectura del archivo proyectado
// (p. ej. truncado o en una unidad desconectada) en un error normal.
bool SafeReadInfo(IDecoder& decoder, ImageInfo& info);
bool SafeDecode(IDecoder& decoder, const DecodeTarget& target, const std::stop_token& stop);
