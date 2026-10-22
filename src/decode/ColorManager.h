#pragma once

#include <cstdint>
#include <memory>
#include <span>

enum class ColorInput {
    Rgba8,          // con alfa (sin premultiplicar)
    Bgra8,          // alfa 0xFF
    Cmyk8,
    Cmyk8Inverted,  // JPEG de Adobe (APP14): valores almacenados invertidos
};

// Conversión de un perfil ICC embebido a sRGB con Little CMS.
class ColorTransform {
public:
    // nullptr si el perfil ya es sRGB, no corresponde al espacio de entrada o no es válido:
    // en ese caso los píxeles se usan tal cual (camino rápido).
    static std::unique_ptr<ColorTransform> Create(std::span<const uint8_t> icc, ColorInput input);
    ~ColorTransform();
    ColorTransform(const ColorTransform&) = delete;
    ColorTransform& operator=(const ColorTransform&) = delete;

    // Convierte a BGRA8 sin premultiplicar. Con entrada Rgba8/Bgra8 copia el alfa;
    // con CMYK no escribe el canal alfa. Solo escribe en `dst` (apto para write-combined).
    void apply(const uint8_t* src, uint32_t srcStride, uint8_t* dst, uint32_t dstStride, uint32_t width,
               uint32_t height) const;

private:
    explicit ColorTransform(void* handle) : handle_(handle) {}
    void* handle_;
};

// CMYK → BGRA aproximado, para JPEG CMYK sin perfil embebido. Escribe alfa 0xFF.
void NaiveCmykToBgra(const uint8_t* src, uint8_t* dst, uint32_t width, bool inverted);

// BGRA sin premultiplicar → premultiplicado, in situ.
void PremultiplyBgra(uint8_t* p, uint32_t width);
