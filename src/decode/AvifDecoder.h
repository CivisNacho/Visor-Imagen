#pragma once

#include "decode/Decoder.h"

struct avifDecoder;

// libavif con dav1d. Los planos YUV (8–12 bits) se entregan tal cual para convertirlos en la GPU,
// incluido el tone-mapping de PQ/HLG; solo las matrices raras o un perfil ICC no sRGB pasan
// por la conversión de libavif en la CPU.
class AvifDecoder final : public IDecoder {
public:
    static bool Probe(std::span<const uint8_t> bytes);

    explicit AvifDecoder(std::span<const uint8_t> bytes);
    ~AvifDecoder() override;

    bool readInfo(ImageInfo& info) override;
    bool yuvLayout(uint32_t denominator, YuvLayout& layout) override;
    bool decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) override;
    FrameResult decodeNextFrame(const DecodeTarget& target, uint32_t& delayMs, const std::stop_token& stop) override;
    // Solo por la vía YUV: el shader entrega Rgba16F sin tone-mapping.
    bool supportsHdrOutput() const override { return hdr_ && gpu_; }

private:
    bool write(const DecodeTarget& target);

    std::span<const uint8_t> bytes_;
    avifDecoder* decoder_;
    bool gpu_ = false;  // planos YUV a la GPU
    bool hdr_ = false;
    bool needsTransform_ = false;
    uint32_t framesDecoded_ = 0;
    // Lo que se reservó en el destino. La cabecera (av1C, ispe) puede no coincidir con el flujo AV1, y libavif adopta
    // la profundidad y el submuestreo del flujo: cada fotograma se comprueba antes de copiarlo.
    uint32_t width_ = 0, height_ = 0, depth_ = 0, yuvFormat_ = 0;
};
