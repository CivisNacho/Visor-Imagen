#pragma once

#include "decode/Decoder.h"

#include <cstring>
#include <memory>
#include <vector>

struct WebPAnimDecoder;
class ColorTransform;

// libwebp: estático (directo a la textura si es opaco) y animado (WebPAnimDecoder).
class WebpDecoder final : public IDecoder {
public:
    static bool Probe(std::span<const uint8_t> bytes) {
        return bytes.size() >= 12 && std::memcmp(bytes.data(), "RIFF", 4) == 0 &&
               std::memcmp(bytes.data() + 8, "WEBP", 4) == 0;
    }

    explicit WebpDecoder(std::span<const uint8_t> bytes);
    ~WebpDecoder() override;

    bool readInfo(ImageInfo& info) override;
    bool decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) override;
    FrameResult decodeNextFrame(const DecodeTarget& target, uint32_t& delayMs, const std::stop_token& stop) override;

private:
    std::span<const uint8_t> bytes_;
    uint32_t width_ = 0, height_ = 0;
    bool hasAlpha_ = false;
    std::vector<uint8_t> icc_;
    WebPAnimDecoder* anim_ = nullptr;
    int lastTimestamp_ = 0;
    uint32_t framesDecoded_ = 0;
};
