#include "decode/WebpDecoder.h"

#include "decode/ColorManager.h"
#include "decode/Exif.h"
#include "decode/Parallel.h"

#include <webp/decode.h>
#include <webp/demux.h>

#include <algorithm>

WebpDecoder::WebpDecoder(std::span<const uint8_t> bytes) : bytes_(bytes) {}

WebpDecoder::~WebpDecoder() {
    if (anim_)
        WebPAnimDecoderDelete(anim_);
}

bool WebpDecoder::readInfo(ImageInfo& info) {
    const WebPData data{bytes_.data(), bytes_.size()};
    WebPDemuxer* demux = WebPDemux(&data);
    if (!demux)
        return false;
    width_ = WebPDemuxGetI(demux, WEBP_FF_CANVAS_WIDTH);
    height_ = WebPDemuxGetI(demux, WEBP_FF_CANVAS_HEIGHT);
    const uint32_t flags = WebPDemuxGetI(demux, WEBP_FF_FORMAT_FLAGS);
    const uint32_t frames = WebPDemuxGetI(demux, WEBP_FF_FRAME_COUNT);
    WebPChunkIterator chunk;
    if (WebPDemuxGetChunk(demux, "EXIF", 1, &chunk)) {
        info.orientation = ExifOrientationWithHeader({chunk.chunk.bytes, chunk.chunk.size});
        WebPDemuxReleaseChunkIterator(&chunk);
    }
    if (WebPDemuxGetChunk(demux, "ICCP", 1, &chunk)) {
        icc_.assign(chunk.chunk.bytes, chunk.chunk.bytes + chunk.chunk.size);
        WebPDemuxReleaseChunkIterator(&chunk);
    }
    WebPDemuxDelete(demux);

    if (width_ == 0 || height_ == 0)
        return false;
    hasAlpha_ = (flags & ALPHA_FLAG) != 0;
    info.width = width_;
    info.height = height_;
    info.animated = (flags & ANIMATION_FLAG) && frames > 1;
    info.hasAlpha = hasAlpha_ || info.animated;
    info.format = info.animated ? L"WebP animado" : L"WebP";
    return true;
}

bool WebpDecoder::decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) {
    if (denominator != 1 || stop.stop_requested())
        return false;
    const auto transform = ColorTransform::Create(icc_, ColorInput::Bgra8);

    WebPDecoderConfig config;
    if (!WebPInitDecoderConfig(&config))
        return false;
    config.options.use_threads = 1;
    WebPDecBuffer& out = config.output;
    out.is_external_memory = 1;

    // Opaco y sin perfil: libwebp escribe directamente en la textura (solo escrituras).
    // Con alfa premultiplica releyendo la salida, y con perfil hay que convertir antes:
    // en ambos casos se decodifica en RAM y se copia.
    const bool direct = !hasAlpha_ && !transform;
    std::vector<uint8_t> buffer;
    const uint32_t stride = width_ * 4;
    out.colorspace = transform ? MODE_BGRA : MODE_bgrA;
    if (direct) {
        out.u.RGBA.rgba = target.data;
        out.u.RGBA.stride = int(target.pitch);
        out.u.RGBA.size = size_t(target.pitch) * height_;
    } else {
        buffer.resize(size_t(stride) * height_);
        out.u.RGBA.rgba = buffer.data();
        out.u.RGBA.stride = int(stride);
        out.u.RGBA.size = buffer.size();
    }
    const VP8StatusCode status = WebPDecode(bytes_.data(), bytes_.size(), &config);
    WebPFreeDecBuffer(&out);
    if (status != VP8_STATUS_OK)
        return false;
    if (direct)
        return true;

    ParallelRows(width_, height_, [&](uint32_t y0, uint32_t y1) {
        std::vector<uint8_t> row(stride);
        for (uint32_t y = y0; y < y1; ++y) {
            const uint8_t* src = buffer.data() + size_t(y) * stride;
            if (transform) {
                transform->apply(src, stride, row.data(), stride, width_, 1);
                PremultiplyBgra(row.data(), width_);
                src = row.data();
            }
            std::memcpy(target.data + size_t(y) * target.pitch, src, stride);
        }
    });
    return true;
}

FrameResult WebpDecoder::decodeNextFrame(const DecodeTarget& target, uint32_t& delayMs, const std::stop_token& stop) {
    if (stop.stop_requested())
        return FrameResult::Error;
    if (!anim_) {
        WebPAnimDecoderOptions options;
        if (!WebPAnimDecoderOptionsInit(&options))
            return FrameResult::Error;
        options.color_mode = MODE_bgrA;
        options.use_threads = 1;
        const WebPData data{bytes_.data(), bytes_.size()};
        anim_ = WebPAnimDecoderNew(&data, &options);
        if (!anim_)
            return FrameResult::Error;
    }
    if (!WebPAnimDecoderHasMoreFrames(anim_))
        return FrameResult::End;
    uint8_t* canvas = nullptr;
    int timestamp = 0;
    if (!WebPAnimDecoderGetNext(anim_, &canvas, &timestamp))
        return framesDecoded_ == 0 ? FrameResult::Error : FrameResult::End;
    ++framesDecoded_;
    delayMs = NormalizeFrameDelay(uint32_t(std::max(0, timestamp - lastTimestamp_)));
    lastTimestamp_ = timestamp;
    const size_t stride = size_t(width_) * 4;
    for (uint32_t y = 0; y < height_; ++y)
        std::memcpy(target.data + y * target.pitch, canvas + y * stride, stride);
    return FrameResult::Frame;
}
