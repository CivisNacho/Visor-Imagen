#pragma once

#include "decode/Decoder.h"

#include <vector>

class ColorTransform;

// libjpeg-turbo (API TurboJPEG 3, SIMD).
class JpegDecoder final : public IDecoder {
public:
    static bool Probe(std::span<const uint8_t> bytes) {
        return bytes.size() >= 3 && bytes[0] == 0xFF && bytes[1] == 0xD8 && bytes[2] == 0xFF;
    }

    explicit JpegDecoder(std::span<const uint8_t> bytes);
    ~JpegDecoder() override;

    bool readInfo(ImageInfo& info) override;
    // Escalado en el dominio DCT: 1/8 cuesta una fracción de la decodificación completa.
    uint32_t maxScaleDenominator() const override { return 8; }
    bool decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) override;
    bool embeddedPreview(uint32_t& width, uint32_t& height) override;
    bool decodeEmbeddedPreview(const DecodeTarget& target, const std::stop_token& stop) override;

private:
    void scanMarkers();
    bool decompress(uint8_t* data, uint32_t pitch, uint32_t width, uint32_t height, uint32_t denominator, bool cmyk,
                    const std::stop_token& stop, const ColorTransform* transform = nullptr);

    std::span<const uint8_t> bytes_;
    void* handle_;
    bool cmyk_ = false;
    bool adobe_ = false;  // APP14 de Adobe: CMYK almacenado invertido
    uint8_t orientation_ = 1;
    std::vector<uint8_t> icc_;
    std::span<const uint8_t> preview_;  // vista previa MPF elegida (vacía si no hay)
    uint32_t previewWidth_ = 0, previewHeight_ = 0;
};
