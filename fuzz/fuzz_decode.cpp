// libFuzzer: los decodificadores que corren dentro de Visor.exe (sin aislar): JPEG (con MPF y división en
// franjas), PNG/APNG, GIF, WebP, AVIF, JPEG XL y WIC. Mismo recorrido que DecodeScheduler: readInfo, vista previa
// MPF, escalas reducidas, planos YUV, salida HDR y fotogramas de animación.
#include "decode/AvifDecoder.h"
#include "decode/GifDecoder.h"
#include "decode/JpegDecoder.h"
#include "decode/JxlImageDecoder.h"
#include "decode/PngDecoder.h"
#include "decode/WebpDecoder.h"
#include "decode/WicDecoder.h"

#include <windows.h>

#include <memory>
#include <vector>

namespace {

// Acota la memoria por iteración: lo que interesa es el parser, no el tamaño de la salida.
constexpr uint64_t kMaxPixels = uint64_t(1) << 22;
constexpr int kMaxFrames = 8;

std::unique_ptr<IDecoder> Create(std::span<const uint8_t> bytes) {
    if (JpegDecoder::Probe(bytes))
        return std::make_unique<JpegDecoder>(bytes);
    if (PngDecoder::Probe(bytes))
        return std::make_unique<PngDecoder>(bytes);
    if (GifDecoder::Probe(bytes))
        return std::make_unique<GifDecoder>(bytes);
    if (WebpDecoder::Probe(bytes))
        return std::make_unique<WebpDecoder>(bytes);
    if (AvifDecoder::Probe(bytes))
        return std::make_unique<AvifDecoder>(bytes);
    if (JxlImageDecoder::Probe(bytes))
        return std::make_unique<JxlImageDecoder>(bytes);
    return WicDecoder::Create(bytes);
}

// Destino como el del scheduler: BGRA (o Rgba16F) con pitch exacto, o los planos YUV que declara el decodificador.
struct Target {
    std::vector<uint8_t> memory[4];
    DecodeTarget target{};

    bool allocate(uint32_t width, uint32_t height, PixelFormat format, const YuvLayout* yuv) {
        target.format = format;
        uint8_t** pointers[4] = {&target.data, &target.planes[0], &target.planes[1], &target.planes[2]};
        uint32_t* pitches[4] = {&target.pitch, &target.planePitch[0], &target.planePitch[1], &target.planePitch[2]};
        for (int i = 0; i < 4; ++i) {
            const uint32_t w = yuv ? yuv->planeWidth[i] : i == 0 ? width : 0;
            const uint32_t h = yuv ? yuv->planeHeight[i] : i == 0 ? height : 0;
            if (!w || !h)
                continue;
            if (uint64_t(w) * h > kMaxPixels)
                return false;
            *pitches[i] = w * (yuv ? (yuv->sixteenBit ? 2 : 1) : BytesPerPixel(format));
            memory[i].resize(size_t(*pitches[i]) * h);
            *pointers[i] = memory[i].data();
        }
        return target.data != nullptr;
    }
};

}  // namespace

extern "C" int LLVMFuzzerInitialize(int*, char***) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::span<const uint8_t> bytes(data, size);
    const std::stop_token stop;
    auto decoder = Create(bytes);
    ImageInfo info;
    if (!decoder || !decoder->readInfo(info) || !info.width || !info.height)
        return 0;

    if (uint32_t pw = 0, ph = 0; decoder->embeddedPreview(pw, ph) && uint64_t(pw) * ph <= kMaxPixels) {
        Target preview;
        if (preview.allocate(pw, ph, PixelFormat::Bgra8, nullptr))
            decoder->decodeEmbeddedPreview(preview.target, stop);
    }

    if (info.animated) {
        YuvLayout layout;
        const bool yuv = decoder->yuvLayout(1, layout);
        Target frame;
        if (!frame.allocate(info.width, info.height, PixelFormat::Bgra8, yuv ? &layout : nullptr))
            return 0;
        uint32_t delay = 0;
        for (int i = 0; i < kMaxFrames && decoder->decodeNextFrame(frame.target, delay, stop) == FrameResult::Frame; ++i) {
        }
        return 0;
    }

    // De la menor escala a la completa, como la vista previa y luego la imagen entera (el mismo decodificador).
    for (uint32_t denominator = decoder->maxScaleDenominator(); denominator >= 1; denominator /= 2) {
        const uint32_t width = ScaledSize(info.width, denominator);
        const uint32_t height = ScaledSize(info.height, denominator);
        YuvLayout layout;
        const bool yuv = decoder->yuvLayout(denominator, layout);
        const PixelFormat format = info.hdr && decoder->supportsHdrOutput() ? PixelFormat::Rgba16F : PixelFormat::Bgra8;
        if (yuv)
            layout.hdrOutput = format == PixelFormat::Rgba16F;
        Target target;
        if (target.allocate(width, height, format, yuv ? &layout : nullptr))
            decoder->decode(target.target, denominator, stop);
        if (denominator == 1)
            break;
    }
    return 0;
}
