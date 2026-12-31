#include "decode/AvifDecoder.h"

#include "decode/ColorManager.h"
#include "decode/Parallel.h"

#include <avif/avif.h>

#include <algorithm>
#include <cstring>
#include <new>
#include <vector>

namespace {

// irot (giros antihorarios de 90°) seguido de imir → orientación EXIF equivalente.
uint8_t Orientation(const avifImage* image) {
    const uint32_t angle = (image->transformFlags & AVIF_TRANSFORM_IROT) ? image->irot.angle & 3 : 0;
    static const uint8_t plain[4] = {1, 8, 3, 6};
    static const uint8_t leftRight[4] = {2, 7, 4, 5};
    static const uint8_t topBottom[4] = {4, 5, 2, 7};
    if (!(image->transformFlags & AVIF_TRANSFORM_IMIR))
        return plain[angle];
    return image->imir.axis == 0 ? topBottom[angle] : leftRight[angle];
}

bool MatrixCoefficients(uint16_t mc, YuvLayout& layout) {
    switch (mc) {
    case AVIF_MATRIX_COEFFICIENTS_IDENTITY:
        layout.identity = true;
        return true;
    case AVIF_MATRIX_COEFFICIENTS_BT709:
        layout.kr = 0.2126f, layout.kb = 0.0722f;
        return true;
    case AVIF_MATRIX_COEFFICIENTS_UNSPECIFIED:  // libavif también asume BT.601
    case AVIF_MATRIX_COEFFICIENTS_BT470BG:
    case AVIF_MATRIX_COEFFICIENTS_BT601:
        layout.kr = 0.299f, layout.kb = 0.114f;
        return true;
    case AVIF_MATRIX_COEFFICIENTS_BT2020_NCL:
        layout.kr = 0.2627f, layout.kb = 0.0593f;
        return true;
    default:
        return false;
    }
}

}  // namespace

bool AvifDecoder::Probe(std::span<const uint8_t> bytes) {
    const avifROData data{bytes.data(), bytes.size()};
    return bytes.size() >= 12 && avifPeekCompatibleFileType(&data);
}

AvifDecoder::AvifDecoder(std::span<const uint8_t> bytes) : bytes_(bytes), decoder_(avifDecoderCreate()) {
    if (!decoder_)
        throw std::bad_alloc();
    decoder_->maxThreads = int(AvailableProcessors());
    decoder_->strictFlags = AVIF_STRICT_DISABLED;  // tolerante, como los navegadores
}

AvifDecoder::~AvifDecoder() {
    avifDecoderDestroy(decoder_);
}

bool AvifDecoder::readInfo(ImageInfo& info) {
    if (avifDecoderSetIOMemory(decoder_, bytes_.data(), bytes_.size()) != AVIF_RESULT_OK ||
        avifDecoderParse(decoder_) != AVIF_RESULT_OK)
        return false;
    const avifImage* image = decoder_->image;
    if (image->width == 0 || image->height == 0)
        return false;
    needsTransform_ = image->icc.size > 0 &&
                      ColorTransform::Create({image->icc.data, image->icc.size}, ColorInput::Bgra8) != nullptr;
    width_ = info.width = image->width;
    height_ = info.height = image->height;
    info.hasAlpha = decoder_->alphaPresent;
    info.animated = decoder_->imageCount > 1;
    info.orientation = Orientation(image);
    info.hdr = image->transferCharacteristics == AVIF_TRANSFER_CHARACTERISTICS_PQ ||
               image->transferCharacteristics == AVIF_TRANSFER_CHARACTERISTICS_HLG;
    if (info.hdr)
        info.peakNits = image->transferCharacteristics == AVIF_TRANSFER_CHARACTERISTICS_PQ && image->clli.maxCLL > 0
                            ? float(image->clli.maxCLL)
                            : kDefaultPeakNits;
    hdr_ = info.hdr;
    info.format = info.animated ? L"AVIF animado" : L"AVIF";
    return true;
}

bool AvifDecoder::yuvLayout(uint32_t denominator, YuvLayout& layout) {
    const avifImage* image = decoder_->image;
    if (denominator != 1 || needsTransform_ || image->depth > 12 || !MatrixCoefficients(image->matrixCoefficients, layout))
        return false;
    switch (image->yuvFormat) {
    case AVIF_PIXEL_FORMAT_YUV444: break;
    case AVIF_PIXEL_FORMAT_YUV422: layout.chromaShiftX = 1; break;
    case AVIF_PIXEL_FORMAT_YUV420: layout.chromaShiftX = layout.chromaShiftY = 1; break;
    case AVIF_PIXEL_FORMAT_YUV400: break;
    default: return false;
    }
    layout.planeWidth[0] = image->width;
    layout.planeHeight[0] = image->height;
    if (image->yuvFormat != AVIF_PIXEL_FORMAT_YUV400) {
        for (int c = 1; c <= 2; ++c) {
            layout.planeWidth[c] = (image->width + layout.chromaShiftX) >> layout.chromaShiftX;
            layout.planeHeight[c] = (image->height + layout.chromaShiftY) >> layout.chromaShiftY;
        }
    }
    if (decoder_->alphaPresent) {
        layout.planeWidth[3] = image->width;
        layout.planeHeight[3] = image->height;
    }
    layout.bitDepth = uint8_t(image->depth);
    layout.sixteenBit = image->depth > 8;
    layout.fullRange = image->yuvRange == AVIF_RANGE_FULL;
    layout.transfer = image->transferCharacteristics == AVIF_TRANSFER_CHARACTERISTICS_PQ    ? Transfer::Pq
                      : image->transferCharacteristics == AVIF_TRANSFER_CHARACTERISTICS_HLG ? Transfer::Hlg
                                                                                            : Transfer::Srgb;
    layout.primaries = image->colorPrimaries == AVIF_COLOR_PRIMARIES_BT2020 ? Primaries::Bt2020
                       : image->colorPrimaries == AVIF_COLOR_PRIMARIES_SMPTE432 ||
                               image->colorPrimaries == AVIF_COLOR_PRIMARIES_SMPTE431
                           ? Primaries::DisplayP3
                           : Primaries::Bt709;
    if (image->clli.maxCLL > 0)
        layout.peakNits = float(image->clli.maxCLL);
    layout.alphaPremultiplied = image->alphaPremultiplied;
    depth_ = image->depth;
    yuvFormat_ = uint32_t(image->yuvFormat);
    gpu_ = true;
    return true;
}

// Copia el fotograma actual al destino: planos tal cual, o BGRA convertido por libavif.
bool AvifDecoder::write(const DecodeTarget& target) {
    const avifImage* image = decoder_->image;
    if (image->width != width_ || image->height != height_)
        return false;
    if (gpu_) {
        if (image->depth != depth_ || uint32_t(image->yuvFormat) != yuvFormat_)
            return false;
        const size_t sample = image->depth > 8 ? 2 : 1;
        const auto copyPlane = [&](const uint8_t* src, uint32_t srcStride, uint8_t* dst, uint32_t dstStride,
                                   uint32_t width, uint32_t height) {
            if (!src || !dst)
                return;
            for (uint32_t y = 0; y < height; ++y)
                std::memcpy(dst + size_t(y) * dstStride, src + size_t(y) * srcStride, width * sample);
        };
        const uint32_t chromaWidth = image->yuvFormat == AVIF_PIXEL_FORMAT_YUV444 ? image->width : (image->width + 1) >> 1;
        const uint32_t chromaHeight =
            image->yuvFormat == AVIF_PIXEL_FORMAT_YUV420 ? (image->height + 1) >> 1 : image->height;
        copyPlane(image->yuvPlanes[0], image->yuvRowBytes[0], target.data, target.pitch, image->width, image->height);
        if (image->yuvFormat != AVIF_PIXEL_FORMAT_YUV400) {
            copyPlane(image->yuvPlanes[1], image->yuvRowBytes[1], target.planes[0], target.planePitch[0], chromaWidth, chromaHeight);
            copyPlane(image->yuvPlanes[2], image->yuvRowBytes[2], target.planes[1], target.planePitch[1], chromaWidth, chromaHeight);
        }
        copyPlane(image->alphaPlane, image->alphaRowBytes, target.planes[2], target.planePitch[2], image->width, image->height);
        return true;
    }

    const auto transform = needsTransform_ ? ColorTransform::Create({image->icc.data, image->icc.size}, ColorInput::Bgra8)
                                           : nullptr;
    avifRGBImage rgb;
    avifRGBImageSetDefaults(&rgb, image);
    rgb.format = AVIF_RGB_FORMAT_BGRA;
    rgb.depth = 8;
    rgb.alphaPremultiplied = transform ? AVIF_FALSE : AVIF_TRUE;
    const uint32_t stride = image->width * 4;
    std::vector<uint8_t> pixels(size_t(stride) * image->height);
    rgb.pixels = pixels.data();
    rgb.rowBytes = stride;
    rgb.maxThreads = decoder_->maxThreads;
    if (avifImageYUVToRGB(image, &rgb) != AVIF_RESULT_OK)
        return false;
    ParallelRows(image->width, image->height, [&](uint32_t y0, uint32_t y1) {
        std::vector<uint8_t> row(stride);
        for (uint32_t y = y0; y < y1; ++y) {
            const uint8_t* src = pixels.data() + size_t(y) * stride;
            if (transform) {
                transform->apply(src, stride, row.data(), stride, image->width, 1);
                PremultiplyBgra(row.data(), image->width);
                src = row.data();
            }
            std::memcpy(target.data + size_t(y) * target.pitch, src, stride);
        }
    });
    return true;
}

bool AvifDecoder::decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) {
    if (denominator != 1 || stop.stop_requested() || avifDecoderNextImage(decoder_) != AVIF_RESULT_OK)
        return false;
    return write(target);
}

FrameResult AvifDecoder::decodeNextFrame(const DecodeTarget& target, uint32_t& delayMs, const std::stop_token& stop) {
    if (stop.stop_requested())
        return FrameResult::Error;
    const avifResult result = avifDecoderNextImage(decoder_);
    if (result == AVIF_RESULT_NO_IMAGES_REMAINING)
        return FrameResult::End;
    if (result != AVIF_RESULT_OK || !write(target))
        return framesDecoded_ == 0 ? FrameResult::Error : FrameResult::End;
    ++framesDecoded_;
    delayMs = NormalizeFrameDelay(uint32_t(decoder_->imageTiming.duration * 1000.0 + 0.5));
    return FrameResult::Frame;
}
