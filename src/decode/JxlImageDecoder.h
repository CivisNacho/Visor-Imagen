#pragma once

#include "decode/Decoder.h"

#include <memory>

// JPEG XL con libjxl (multihilo). Salida convertida a sRGB por el CMS de libjxl, con tone-mapping
// propio del contenido HDR. Sin vista previa progresiva: dibujar la pasada DC a resolución completa
// (JxlDecoderFlushImage) costaba casi lo mismo que la imagen entera y le restaba CPU.
class JxlImageDecoder final : public IDecoder {
public:
    static bool Probe(std::span<const uint8_t> bytes);

    explicit JxlImageDecoder(std::span<const uint8_t> bytes);
    ~JxlImageDecoder() override;

    bool readInfo(ImageInfo& info) override;
    bool decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) override;
    FrameResult decodeNextFrame(const DecodeTarget& target, uint32_t& delayMs, const std::stop_token& stop) override;
    bool supportsHdrOutput() const override { return hdr_; }

    struct Session;

private:
    std::span<const uint8_t> bytes_;
    std::unique_ptr<Session> animation_;
    uint32_t framesDecoded_ = 0;
    bool hdr_ = false;
};
