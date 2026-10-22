#pragma once

#include "decode/Decoder.h"

#include <cstring>
#include <vector>

struct GifFileType;

// giflib, fotograma a fotograma (sin DGifSlurp: un GIF malicioso no puede reservar todo de golpe).
// Siempre usa la vía de fotogramas; un GIF de un solo fotograma acaba como imagen estática.
class GifDecoder final : public IDecoder {
public:
    static bool Probe(std::span<const uint8_t> bytes) {
        return bytes.size() >= 6 && (std::memcmp(bytes.data(), "GIF87a", 6) == 0 || std::memcmp(bytes.data(), "GIF89a", 6) == 0);
    }

    explicit GifDecoder(std::span<const uint8_t> bytes);
    ~GifDecoder() override;

    bool readInfo(ImageInfo& info) override;
    bool decode(const DecodeTarget&, uint32_t, const std::stop_token&) override { return false; }
    FrameResult decodeNextFrame(const DecodeTarget& target, uint32_t& delayMs, const std::stop_token& stop) override;

    // Para la función de lectura de giflib.
    std::span<const uint8_t> bytes_;
    size_t position_ = 0;

private:
    FrameResult end() const { return frames_ == 0 ? FrameResult::Error : FrameResult::End; }

    GifFileType* gif_ = nullptr;
    uint32_t width_ = 0, height_ = 0;
    uint32_t frames_ = 0;
    std::vector<uint8_t> canvas_;    // BGRA premultiplicado
    std::vector<uint8_t> previous_;  // copia para dispose = previous
    std::vector<uint8_t> indices_;
    int lastDisposal_ = 0;
    int lastLeft_ = 0, lastTop_ = 0, lastWidth_ = 0, lastHeight_ = 0;
};
