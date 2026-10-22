#include "decode/Exif.h"

#include <cstring>

uint8_t ExifOrientation(std::span<const uint8_t> tiff) {
    if (tiff.size() < 8)
        return 1;
    const bool little = tiff[0] == 'I' && tiff[1] == 'I';
    if (!little && !(tiff[0] == 'M' && tiff[1] == 'M'))
        return 1;
    const auto read16 = [&](size_t at) -> uint32_t {
        return little ? tiff[at] | (tiff[at + 1] << 8) : (tiff[at] << 8) | tiff[at + 1];
    };
    const auto read32 = [&](size_t at) -> uint32_t {
        return little ? read16(at) | (read16(at + 2) << 16) : (read16(at) << 16) | read16(at + 2);
    };
    if (read16(2) != 42)
        return 1;

    const size_t ifd = read32(4);
    if (ifd > tiff.size() - 2)
        return 1;
    const uint32_t count = read16(ifd);
    for (uint32_t i = 0; i < count; ++i) {
        const size_t entry = ifd + 2 + size_t(i) * 12;
        if (entry + 12 > tiff.size())  // sin restar: con bloques de < 12 bytes, size - 12 se desbordaba
            return 1;
        constexpr uint32_t kOrientationTag = 0x0112;
        constexpr uint32_t kShort = 3;
        if (read16(entry) == kOrientationTag && read16(entry + 2) == kShort) {
            const uint32_t value = read16(entry + 8);
            return value >= 1 && value <= 8 ? uint8_t(value) : 1;
        }
    }
    return 1;
}

uint8_t ExifOrientationWithHeader(std::span<const uint8_t> data) {
    if (data.size() >= 6 && std::memcmp(data.data(), "Exif\0\0", 6) == 0)
        data = data.subspan(6);
    return ExifOrientation(data);
}
