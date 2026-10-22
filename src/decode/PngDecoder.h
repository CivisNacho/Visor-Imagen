#pragma once

#include "decode/Decoder.h"

#include <cstring>

struct spng_ctx;

// libspng, decodificación progresiva fila a fila.
class PngDecoder final : public IDecoder {
public:
    static bool Probe(std::span<const uint8_t> bytes) {
        static const uint8_t signature[8] = {137, 80, 78, 71, 13, 10, 26, 10};
        return bytes.size() >= 8 && std::memcmp(bytes.data(), signature, 8) == 0;
    }

    explicit PngDecoder(std::span<const uint8_t> bytes);
    ~PngDecoder() override;

    bool readInfo(ImageInfo& info) override;
    bool decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) override;

private:
    spng_ctx* ctx_;
};
