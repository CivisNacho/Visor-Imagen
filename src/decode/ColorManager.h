#pragma once

#include "decode/Decoder.h"

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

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
    // RGBA8 con curva sRGB y primarios P3 o BT.2020 (perfil nclx de HEIF) → sRGB. nullptr para BT.709.
    static std::unique_ptr<ColorTransform> CreateFromPrimaries(Primaries primaries);
    // CIELAB de 8 bits (L 0–255, a/b con desplazamiento 128, como PSD) → sRGB.
    static std::unique_ptr<ColorTransform> CreateLab();
    ~ColorTransform();
    ColorTransform(const ColorTransform&) = delete;
    ColorTransform& operator=(const ColorTransform&) = delete;

    // Convierte a BGRA8 sin premultiplicar. Con entrada Rgba8/Bgra8 copia el alfa;
    // con CMYK no escribe el canal alfa. Solo escribe en `dst` (apto para write-combined).
    void apply(const uint8_t* src, uint32_t srcStride, uint8_t* dst, uint32_t dstStride, uint32_t width,
               uint32_t height) const;

private:
    // Perfil de matriz y curvas (los de cámaras y móviles: Display P3, Adobe RGB…): curva por tabla, matriz
    // 3×3 en luz lineal y curva sRGB por tabla. ~5 veces más rápido que lcms y con el mismo resultado (±1).
    struct MatrixShaper {
        float curve[3][256];
        float matrix[9];
        bool rgba;  // entrada RGBA (si no, BGRA)
    };

    explicit ColorTransform(void* handle) : handle_(handle) {}
    void applyShaper(const uint8_t* src, uint8_t* dst, uint32_t width) const;
    void* handle_;
    std::unique_ptr<MatrixShaper> shaper_;
};

// CMYK → BGRA aproximado, para JPEG CMYK sin perfil embebido. Escribe alfa 0xFF.
void NaiveCmykToBgra(const uint8_t* src, uint8_t* dst, uint32_t width, bool inverted);

// BGRA sin premultiplicar → premultiplicado, in situ.
void PremultiplyBgra(uint8_t* p, uint32_t width);
// RGBA sin premultiplicar → BGRA premultiplicado (`src` y `dst` pueden coincidir).
void RgbaToPremultipliedBgra(const uint8_t* src, uint8_t* dst, uint32_t width);

// Luz lineal [0,1] → sRGB de 8 bits (tabla).
uint8_t LinearToSrgb8(float value);

// Luz lineal (1.0 = blanco SDR) → curva sRGB extendida, simétrica y sin tope (PixelFormat::Rgba16F).
float EncodeExtendedSrgb(float linear);
uint16_t FloatToHalf(float value);

// LUT 3D sRGB → perfil ICC de la pantalla: size³ entradas RGBA16 (r varía más rápido, luego g y b).
// Vacía si el perfil no es RGB válido o ya es sRGB (no hace falta convertir).
std::vector<uint16_t> BuildDisplayLut(std::span<const uint8_t> icc, uint32_t size);

// Blanco SDR de referencia (BT.2408) y pico supuesto sin metadatos CLLI, como la vía AVIF.
inline constexpr float kSdrWhiteNits = 203.0f;
inline constexpr float kDefaultPeakNits = 1000.0f;

// Curva de tone-mapping común (la misma que ToneMap() en Yuv.hlsl): sobre el canal máximo,
// intacta hasta la rodilla (75 % del blanco SDR) y Reinhard extendido hasta llevar peakWhite a 1.
float ToneMapHdr(float maxChannel, float peakWhite);

// HDR (PQ/HLG, gamas BT.2020/P3) → sRGB de 8 bits en la CPU, para decodificadores que entregan
// RGB ya convertido desde YUV (HEIC). Mismo resultado que el shader de la vía AVIF.
class HdrToSdr {
public:
    HdrToSdr(Transfer transfer, Primaries primaries, float peakNits);
    // Valores codificados normalizados a [0,1] → B, G, R de 8 bits.
    void convert(float r, float g, float b, uint8_t* bgr) const;
    // Lo mismo sin tone-mapping: luz lineal BT.709 en múltiplos del blanco SDR (para Rgba16F).
    void linear(float r, float g, float b, float* rgb) const;

private:
    Transfer transfer_;
    float peakWhite_;
    float gamut_[3][3];
    std::vector<float> eotf_;  // valor codificado → lineal (múltiplos del blanco SDR; HLG: escena)
};
