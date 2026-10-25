#pragma once

#include "decode/Decoder.h"

#include <cstring>
#include <memory>
#include <vector>

struct spng_ctx;
class ColorTransform;

// libspng, decodificación progresiva fila a fila. APNG: los fotogramas se separan aquí
// (libspng no los soporta), se decodifican como PNG sueltos y se componen sobre el lienzo.
class PngDecoder final : public IDecoder {
public:
    static bool Probe(std::span<const uint8_t> bytes) {
        static const uint8_t signature[8] = {137, 80, 78, 71, 13, 10, 26, 10};
        return bytes.size() >= 8 && std::memcmp(bytes.data(), signature, 8) == 0;
    }

    explicit PngDecoder(std::span<const uint8_t> bytes);
    ~PngDecoder() override;

    bool readInfo(ImageInfo& info) override;
    // Reducida: promedio de bloques d×d mientras salen las filas (el inflado cuesta lo mismo, la memoria no).
    uint32_t maxScaleDenominator() const override { return 8; }
    bool decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) override;
    FrameResult decodeNextFrame(const DecodeTarget& target, uint32_t& delayMs, const std::stop_token& stop) override;

private:
    struct Frame {
        uint32_t width, height, x, y;
        uint32_t delayMs;
        uint8_t dispose, blend;
        std::vector<std::span<const uint8_t>> data;  // contenido de IDAT/fdAT (sin número de secuencia)
    };

    void parseAnimation();
    bool decodeFrame(const Frame& frame, std::vector<uint8_t>& bgra) const;

    std::span<const uint8_t> bytes_;
    spng_ctx* ctx_;
    std::unique_ptr<ColorTransform> transform_;

    // APNG
    std::span<const uint8_t> ihdr_;
    std::vector<std::span<const uint8_t>> paletteChunks_;  // PLTE y tRNS completos, para cada fotograma
    std::vector<Frame> frames_;
    uint32_t canvasWidth_ = 0, canvasHeight_ = 0;
    size_t nextFrame_ = 0;
    std::vector<uint8_t> canvas_;    // BGRA premultiplicado
    std::vector<uint8_t> previous_;  // copia para dispose = previous
};
