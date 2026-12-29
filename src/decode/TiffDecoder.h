#pragma once

#include "decode/Decoder.h"

#include <atomic>
#include <cstring>
#include <vector>

struct tiff;
class ColorTransform;

// libtiff, como respaldo de WIC para las variantes que este no abre (YCbCr sin comprimir, 2–7 bits,
// CIELAB...). Solo en el proceso aislado VisorDecode.exe. Primera página, por TIFFRGBAImage.
class TiffDecoder final : public IDecoder {
public:
    static bool Probe(std::span<const uint8_t> bytes) {
        return bytes.size() >= 8 && (std::memcmp(bytes.data(), "II*\0", 4) == 0 || std::memcmp(bytes.data(), "MM\0*", 4) == 0 ||
                                     std::memcmp(bytes.data(), "II+\0", 4) == 0 || std::memcmp(bytes.data(), "MM\0+", 4) == 0);
    }

    explicit TiffDecoder(std::span<const uint8_t> bytes) : bytes_(bytes) {}
    ~TiffDecoder() override;

    bool readInfo(ImageInfo& info) override;
    bool decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) override;

    // Usado por TIFFClientOpen.
    std::span<const uint8_t> bytes_;
    uint64_t position_ = 0;

private:
    bool decodeBands(const DecodeTarget& target, const ColorTransform* transform, uint32_t bandRows,
                     std::atomic<uint32_t>& next, const std::atomic<bool>& failed, const std::stop_token& stop);

    tiff* tif_ = nullptr;
    uint32_t width_ = 0, height_ = 0;
    uint16_t orientation_ = 1;
    bool alpha_ = false;
    std::vector<uint8_t> icc_;
};
