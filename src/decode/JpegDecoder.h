#pragma once

#include "decode/Decoder.h"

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

private:
    std::span<const uint8_t> bytes_;
    void* handle_;
};
