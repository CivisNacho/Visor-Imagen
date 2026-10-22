#include "decode/JxlImageDecoder.h"

#include <jxl/cms.h>
#include <jxl/decode.h>
#include <jxl/resizable_parallel_runner.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <new>

namespace {

constexpr float kSdrIntensityTarget = 255.0f;
constexpr float kSdrWhiteNits = 203.0f;     // BT.2408
constexpr float kDefaultPeakNits = 1000.0f;  // como la vía AVIF sin metadatos CLLI

// La misma curva que ToneMap() en Yuv.hlsl, para que todos los formatos HDR se vean igual.
float ToneMap(float m, float peakWhite) {
    constexpr float knee = 0.75f;
    if (m <= knee)
        return m;
    const float w = (peakWhite - knee) / (1 - knee);
    const float t = (m - knee) / (1 - knee);
    return knee + (1 - knee) * t * (1 + t / (w * w)) / (1 + t);
}

uint8_t LinearToSrgb8(float v) {
    static const auto table = [] {
        std::array<uint8_t, 4096> t{};
        for (size_t i = 0; i < t.size(); ++i) {
            const float c = float(i) / float(t.size() - 1);
            const float s = c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1 / 2.4f) - 0.055f;
            t[i] = uint8_t(std::lround(s * 255));
        }
        return t;
    }();
    return table[size_t(std::clamp(v, 0.0f, 1.0f) * float(table.size() - 1) + 0.5f)];
}

}  // namespace

// Un decodificador libjxl en marcha sobre el archivo completo. Los píxeles no pasan por un buffer:
// cada hilo de libjxl convierte su tramo de fila a BGRA premultiplicado y lo escribe en `target`.
struct JxlImageDecoder::Session {
    JxlDecoder* decoder = nullptr;
    void* runner = nullptr;
    JxlBasicInfo info{};
    JxlPixelFormat format{4, JXL_TYPE_UINT8, JXL_NATIVE_ENDIAN, 0};
    const DecodeTarget* target = nullptr;  // destino del fotograma en curso
    bool gray = false;
    bool hdr = false;  // salida lineal en float, con tone-mapping propio en store()
    float toSdrWhite = 1, peakWhite = 1;

    Session(std::span<const uint8_t> bytes, int events) {
        decoder = JxlDecoderCreate(nullptr);
        runner = JxlResizableParallelRunnerCreate(nullptr);
        if (!decoder || !runner)
            throw std::bad_alloc();
        JxlDecoderSetParallelRunner(decoder, JxlResizableParallelRunner, runner);
        JxlDecoderSetKeepOrientation(decoder, JXL_TRUE);  // la orientación se aplica en la vista
        JxlDecoderSetCms(decoder, *JxlGetDefaultCms());
        JxlDecoderSubscribeEvents(decoder, events | JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING);
        JxlDecoderSetInput(decoder, bytes.data(), bytes.size());
        JxlDecoderCloseInput(decoder);
    }
    ~Session() {
        JxlResizableParallelRunnerDestroy(runner);
        JxlDecoderDestroy(decoder);
    }

    // Avanza hasta el siguiente evento que no sea de configuración.
    JxlDecoderStatus next() {
        for (;;) {
            const JxlDecoderStatus status = JxlDecoderProcessInput(decoder);
            if (status == JXL_DEC_BASIC_INFO) {
                if (JxlDecoderGetBasicInfo(decoder, &info) != JXL_DEC_SUCCESS)
                    return JXL_DEC_ERROR;
                JxlResizableParallelRunnerSetThreads(runner, JxlResizableParallelRunnerSuggestThreads(info.xsize, info.ysize));
                gray = info.num_color_channels == 1;
                format.num_channels = gray ? 2 : 4;
            } else if (status == JXL_DEC_COLOR_ENCODING) {
                JxlColorEncoding original{};
                hdr = info.intensity_target > kSdrIntensityTarget ||
                      (JxlDecoderGetColorAsEncodedProfile(decoder, JXL_COLOR_PROFILE_TARGET_ORIGINAL, &original) ==
                           JXL_DEC_SUCCESS &&
                       (original.transfer_function == JXL_TRANSFER_FUNCTION_PQ ||
                        original.transfer_function == JXL_TRANSFER_FUNCTION_HLG));
                if (hdr) {
                    // 1.0 lineal = intensity_target nits → múltiplos del blanco SDR → tone-mapping → sRGB.
                    format.data_type = JXL_TYPE_FLOAT;
                    toSdrWhite = info.intensity_target / kSdrWhiteNits;
                    peakWhite = std::max(1.0f, std::min(info.intensity_target, kDefaultPeakNits) / kSdrWhiteNits);
                }
                JxlColorEncoding srgb{};
                srgb.color_space = gray ? JXL_COLOR_SPACE_GRAY : JXL_COLOR_SPACE_RGB;
                srgb.white_point = JXL_WHITE_POINT_D65;
                srgb.primaries = JXL_PRIMARIES_SRGB;
                srgb.transfer_function = hdr ? JXL_TRANSFER_FUNCTION_LINEAR : JXL_TRANSFER_FUNCTION_SRGB;
                srgb.rendering_intent = JXL_RENDERING_INTENT_PERCEPTUAL;
                if (JxlDecoderSetOutputColorProfile(decoder, &srgb, nullptr, 0) != JXL_DEC_SUCCESS)
                    return JXL_DEC_ERROR;
                return status;
            } else if (status == JXL_DEC_NEED_IMAGE_OUT_BUFFER) {
                if (!target || JxlDecoderSetMultithreadedImageOutCallback(decoder, &format, InitOutput, Store,
                                                                          DestroyOutput, this) != JXL_DEC_SUCCESS)
                    return JXL_DEC_ERROR;
            } else {
                return status;
            }
        }
    }

    static void* InitOutput(void* session, size_t, size_t) { return session; }
    static void DestroyOutput(void*) {}

    // Llamada en paralelo desde los hilos de libjxl, cada una con un tramo de fila distinto.
    // Escribe píxeles de 32 bits consecutivos: apto para la memoria write-combined de la textura.
    static void Store(void* opaque, size_t, size_t x, size_t y, size_t count, const void* pixels) {
        const auto& s = *static_cast<const Session*>(opaque);
        auto* dst = reinterpret_cast<uint32_t*>(s.target->data + y * s.target->pitch) + x;
        const size_t channels = s.format.num_channels;
        const bool alpha = s.info.alpha_bits > 0;
        const bool premultiply = alpha && !s.info.alpha_premultiplied;
        for (size_t i = 0; i < count; ++i) {
            uint32_t r, g, b, a = 255;
            if (s.hdr) {
                const float* p = static_cast<const float*>(pixels) + i * channels;
                float fr = p[0] * s.toSdrWhite, fg = p[s.gray ? 0 : 1] * s.toSdrWhite, fb = p[s.gray ? 0 : 2] * s.toSdrWhite;
                if (const float m = std::max({fr, fg, fb}); m > 0) {
                    const float k = ToneMap(m, s.peakWhite) / m;
                    fr *= k, fg *= k, fb *= k;
                }
                r = LinearToSrgb8(fr), g = LinearToSrgb8(fg), b = LinearToSrgb8(fb);
                if (alpha)
                    a = uint32_t(std::lround(std::clamp(p[channels - 1], 0.0f, 1.0f) * 255));
            } else {
                const uint8_t* p = static_cast<const uint8_t*>(pixels) + i * channels;
                r = p[0], g = p[s.gray ? 0 : 1], b = p[s.gray ? 0 : 2];
                if (alpha)
                    a = p[channels - 1];
            }
            if (premultiply && a != 255) {
                r = (r * a + 127) / 255;
                g = (g * a + 127) / 255;
                b = (b * a + 127) / 255;
            }
            dst[i] = b | (g << 8) | (r << 16) | (a << 24);
        }
    }
};

bool JxlImageDecoder::Probe(std::span<const uint8_t> bytes) {
    const JxlSignature signature = JxlSignatureCheck(bytes.data(), bytes.size());
    return signature == JXL_SIG_CODESTREAM || signature == JXL_SIG_CONTAINER;
}

JxlImageDecoder::JxlImageDecoder(std::span<const uint8_t> bytes) : bytes_(bytes) {}

JxlImageDecoder::~JxlImageDecoder() = default;

bool JxlImageDecoder::readInfo(ImageInfo& info) {
    Session session(bytes_, 0);
    if (session.next() != JXL_DEC_COLOR_ENCODING)
        return false;
    const JxlBasicInfo& basic = session.info;
    JxlColorEncoding original{};
    if (JxlDecoderGetColorAsEncodedProfile(session.decoder, JXL_COLOR_PROFILE_TARGET_ORIGINAL, &original) == JXL_DEC_SUCCESS)
        info.hdr = original.transfer_function == JXL_TRANSFER_FUNCTION_PQ ||
                   original.transfer_function == JXL_TRANSFER_FUNCTION_HLG;
    info.hdr = info.hdr || basic.intensity_target > kSdrIntensityTarget;
    info.width = basic.xsize;
    info.height = basic.ysize;
    info.hasAlpha = basic.alpha_bits > 0;
    info.animated = basic.have_animation;
    info.orientation = uint8_t(std::clamp(int(basic.orientation), 1, 8));
    info.format = info.animated ? L"JPEG XL animado" : L"JPEG XL";
    return basic.xsize > 0 && basic.ysize > 0;
}

bool JxlImageDecoder::decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) {
    if (denominator != 1)
        return false;
    Session session(bytes_, JXL_DEC_FULL_IMAGE);
    session.target = &target;
    for (;;) {
        if (stop.stop_requested())
            return false;
        const JxlDecoderStatus status = session.next();
        if (status == JXL_DEC_FULL_IMAGE)
            return true;
        if (status != JXL_DEC_COLOR_ENCODING)
            return false;
    }
}

FrameResult JxlImageDecoder::decodeNextFrame(const DecodeTarget& target, uint32_t& delayMs, const std::stop_token& stop) {
    if (!animation_)
        animation_ = std::make_unique<Session>(bytes_, JXL_DEC_FRAME | JXL_DEC_FULL_IMAGE);
    animation_->target = &target;
    const auto end = [&] { return framesDecoded_ == 0 ? FrameResult::Error : FrameResult::End; };
    for (;;) {
        if (stop.stop_requested())
            return FrameResult::Error;
        const JxlDecoderStatus status = animation_->next();
        if (status == JXL_DEC_FRAME) {
            JxlFrameHeader header{};
            const auto& animation = animation_->info.animation;
            if (JxlDecoderGetFrameHeader(animation_->decoder, &header) == JXL_DEC_SUCCESS && animation.tps_numerator)
                delayMs = NormalizeFrameDelay(uint32_t(uint64_t(header.duration) * 1000 * animation.tps_denominator /
                                                       animation.tps_numerator));
        } else if (status == JXL_DEC_FULL_IMAGE) {
            ++framesDecoded_;
            return FrameResult::Frame;
        } else if (status == JXL_DEC_SUCCESS) {
            return framesDecoded_ == 0 ? FrameResult::Error : FrameResult::End;
        } else if (status != JXL_DEC_COLOR_ENCODING) {
            return end();
        }
    }
}
