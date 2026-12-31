#include "decode/GifDecoder.h"

#include <gif_lib.h>

#include <algorithm>

namespace {

int ReadFromMemory(GifFileType* gif, GifByteType* buffer, int length) {
    auto* self = static_cast<GifDecoder*>(gif->UserData);
    const size_t available = self->bytes_.size() - self->position_;
    const size_t count = std::min(available, size_t(std::max(length, 0)));
    std::memcpy(buffer, self->bytes_.data() + self->position_, count);
    self->position_ += count;
    return int(count);
}

}  // namespace

GifDecoder::GifDecoder(std::span<const uint8_t> bytes) : bytes_(bytes) {}

GifDecoder::~GifDecoder() {
    if (gif_)
        DGifCloseFile(gif_, nullptr);
}

bool GifDecoder::readInfo(ImageInfo& info) {
    int error = 0;
    gif_ = DGifOpen(this, ReadFromMemory, &error);
    if (!gif_ || gif_->SWidth <= 0 || gif_->SHeight <= 0)
        return false;
    width_ = uint32_t(gif_->SWidth);
    height_ = uint32_t(gif_->SHeight);
    info.width = width_;
    info.height = height_;
    info.hasAlpha = true;
    info.animated = true;
    info.format = L"GIF";
    return true;
}

FrameResult GifDecoder::decodeNextFrame(const DecodeTarget& target, uint32_t& delayMs, const std::stop_token& stop) {
    if (!gif_ || stop.stop_requested())
        return FrameResult::Error;
    GraphicsControlBlock gcb{DISPOSAL_UNSPECIFIED, false, 0, NO_TRANSPARENT_COLOR};

    // Avanza hasta el siguiente descriptor de imagen, recogiendo su bloque de control.
    for (;;) {
        GifRecordType type;
        if (DGifGetRecordType(gif_, &type) == GIF_ERROR || type == TERMINATE_RECORD_TYPE)
            return end();
        if (type == EXTENSION_RECORD_TYPE) {
            int code = 0;
            GifByteType* extension = nullptr;
            if (DGifGetExtension(gif_, &code, &extension) == GIF_ERROR)
                return end();
            if (code == GRAPHICS_EXT_FUNC_CODE && extension && extension[0] >= 4)
                DGifExtensionToGCB(extension[0], extension + 1, &gcb);
            while (extension) {
                if (DGifGetExtensionNext(gif_, &extension) == GIF_ERROR)
                    return end();
            }
            continue;
        }
        if (type == IMAGE_DESC_RECORD_TYPE)
            break;
    }
    if (DGifGetImageDesc(gif_) == GIF_ERROR)
        return end();

    const GifImageDesc& desc = gif_->Image;
    const ColorMapObject* colors = desc.ColorMap ? desc.ColorMap : gif_->SColorMap;
    if (!colors || desc.Width <= 0 || desc.Height <= 0 || desc.Width > 0xFFFF || desc.Height > 0xFFFF)
        return end();
    const auto frameWidth = uint32_t(desc.Width);
    const auto frameHeight = uint32_t(desc.Height);

    const size_t canvasRow = size_t(width_) * 4;
    if (canvas_.empty())
        canvas_.assign(canvasRow * height_, 0);

    // Recorte al lienzo: hay GIF con fotogramas que se salen.
    const auto clip = [&](int left, int top, int w, int h, uint32_t& x0, uint32_t& y0, uint32_t& x1, uint32_t& y1) {
        x0 = uint32_t(std::clamp(left, 0, int(width_)));
        y0 = uint32_t(std::clamp(top, 0, int(height_)));
        x1 = uint32_t(std::clamp(left + w, 0, int(width_)));
        y1 = uint32_t(std::clamp(top + h, 0, int(height_)));
    };

    // Dispose del fotograma anterior (el fondo se trata como transparente, como los navegadores).
    uint32_t x0, y0, x1, y1;
    clip(lastLeft_, lastTop_, lastWidth_, lastHeight_, x0, y0, x1, y1);
    for (uint32_t y = y0; y < y1 && x1 > x0; ++y) {
        uint8_t* row = canvas_.data() + y * canvasRow + size_t(x0) * 4;
        if (lastDisposal_ == DISPOSE_BACKGROUND)
            std::memset(row, 0, size_t(x1 - x0) * 4);
        else if (lastDisposal_ == DISPOSE_PREVIOUS && !previous_.empty())
            std::memcpy(row, previous_.data() + y * canvasRow + size_t(x0) * 4, size_t(x1 - x0) * 4);
    }
    if (gcb.DisposalMode == DISPOSE_PREVIOUS)
        previous_ = canvas_;

    // Fila a fila: el fotograma puede declarar hasta 65535 × 65535 sobre un lienzo pequeño, y solo se guarda una fila
    // de índices. Las que caen fuera del lienzo se leen igual, para seguir en el flujo LZW.
    clip(desc.Left, desc.Top, desc.Width, desc.Height, x0, y0, x1, y1);
    indices_.resize(frameWidth);
    const auto paintLine = [&](uint32_t frameY) {
        if (stop.stop_requested() || DGifGetLine(gif_, indices_.data(), int(frameWidth)) == GIF_ERROR)
            return false;
        // Left/Top pueden dejar la fila fuera tras el recorte: índices en aritmética con signo.
        const int y = desc.Top + int(frameY);
        if (y < int(y0) || y >= int(y1))
            return true;
        uint8_t* dst = canvas_.data() + size_t(y) * canvasRow;
        for (uint32_t x = x0; x < x1; ++x) {
            const int index = indices_[size_t(int(x) - desc.Left)];
            if (index == gcb.TransparentColor || index >= colors->ColorCount)
                continue;
            const GifColorType& c = colors->Colors[index];
            uint8_t* p = dst + size_t(x) * 4;
            p[0] = c.Blue;
            p[1] = c.Green;
            p[2] = c.Red;
            p[3] = 255;
        }
        return true;
    };
    if (desc.Interlace) {
        static const uint32_t offsets[] = {0, 4, 2, 1};
        static const uint32_t jumps[] = {8, 8, 4, 2};
        for (int pass = 0; pass < 4; ++pass) {
            for (uint32_t y = offsets[pass]; y < frameHeight; y += jumps[pass]) {
                if (!paintLine(y))
                    return end();
            }
        }
    } else {
        for (uint32_t y = 0; y < frameHeight; ++y) {
            if (!paintLine(y))
                return end();
        }
    }
    lastDisposal_ = gcb.DisposalMode;
    lastLeft_ = desc.Left;
    lastTop_ = desc.Top;
    lastWidth_ = desc.Width;
    lastHeight_ = desc.Height;

    for (uint32_t y = 0; y < height_; ++y)
        std::memcpy(target.data + size_t(y) * target.pitch, canvas_.data() + y * canvasRow, canvasRow);
    delayMs = NormalizeFrameDelay(uint32_t(std::max(0, gcb.DelayTime)) * 10);
    ++frames_;
    return FrameResult::Frame;
}
