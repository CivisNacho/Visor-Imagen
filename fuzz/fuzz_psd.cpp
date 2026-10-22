// libFuzzer: parser PSD/PSB (cabecera, recursos, tabla RLE, PackBits, conversión de color).
#include "decode/PsdDecoder.h"

#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    PsdDecoder decoder({data, size});
    ImageInfo info;
    if (!decoder.readInfo(info))
        return 0;
    // Acota la memoria por iteración: lo que interesa es el parser, no el tamaño de la salida.
    for (uint32_t denominator : {1u, 8u}) {
        if (denominator > decoder.maxScaleDenominator())
            continue;
        const uint32_t width = ScaledSize(info.width, denominator);
        const uint32_t height = ScaledSize(info.height, denominator);
        if (uint64_t(width) * height > (uint64_t(1) << 22))
            continue;
        std::vector<uint8_t> pixels(size_t(width) * height * 4);
        decoder.decode({pixels.data(), width * 4}, denominator, std::stop_token{});
    }
    return 0;
}
