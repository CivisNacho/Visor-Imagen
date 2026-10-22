#include "decode/PngDecoder.h"

#include <spng.h>

#include <new>
#include <vector>

namespace {

// RGBA8 → BGRA8 premultiplicado, in situ en un buffer cacheable.
void ToBgraPremultiplied(uint8_t* p, uint32_t width) {
    for (uint32_t x = 0; x < width; ++x, p += 4) {
        uint32_t r = p[0], g = p[1], b = p[2];
        const uint32_t a = p[3];
        if (a != 255) {
            r = (r * a + 127) / 255;
            g = (g * a + 127) / 255;
            b = (b * a + 127) / 255;
        }
        p[0] = uint8_t(b);
        p[1] = uint8_t(g);
        p[2] = uint8_t(r);
    }
}

}  // namespace

PngDecoder::PngDecoder(std::span<const uint8_t> bytes) : ctx_(spng_ctx_new(0)) {
    if (!ctx_)
        throw std::bad_alloc();
    // Tolerante con CRC incorrectos, como la mayoría de visores; límites para chunks maliciosos.
    spng_set_crc_action(ctx_, SPNG_CRC_USE, SPNG_CRC_USE);
    spng_set_chunk_limits(ctx_, size_t(64) << 20, size_t(256) << 20);
    spng_set_png_buffer(ctx_, bytes.data(), bytes.size());
}

PngDecoder::~PngDecoder() {
    spng_ctx_free(ctx_);
}

bool PngDecoder::readInfo(ImageInfo& info) {
    spng_ihdr ihdr{};
    if (spng_get_ihdr(ctx_, &ihdr) != 0)
        return false;
    spng_trns trns{};
    info.width = ihdr.width;
    info.height = ihdr.height;
    info.hasAlpha = ihdr.color_type == SPNG_COLOR_TYPE_GRAYSCALE_ALPHA ||
                    ihdr.color_type == SPNG_COLOR_TYPE_TRUECOLOR_ALPHA || spng_get_trns(ctx_, &trns) == 0;
    info.format = L"PNG";
    return true;
}

bool PngDecoder::decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) {
    if (denominator != 1)
        return false;
    spng_ihdr ihdr{};
    if (spng_get_ihdr(ctx_, &ihdr) != 0)
        return false;
    if (spng_decode_image(ctx_, nullptr, 0, SPNG_FMT_RGBA8, SPNG_DECODE_TRNS | SPNG_DECODE_PROGRESSIVE) != 0)
        return false;

    const size_t rowBytes = size_t(ihdr.width) * 4;
    // Entrelazado: cada pasada reescribe filas, así que se compone en RAM y se copia al final.
    // Sin entrelazar: un único buffer de fila, convertido y copiado de una vez a la textura.
    const bool interlaced = ihdr.interlace_method != SPNG_INTERLACE_NONE;
    std::vector<uint8_t> rows(interlaced ? rowBytes * ihdr.height : rowBytes);

    uint32_t rowsDone = 0;
    int err = 0;
    do {
        if (stop.stop_requested())
            return false;
        spng_row_info rowInfo{};
        err = spng_get_row_info(ctx_, &rowInfo);
        if (err != 0)
            break;
        uint8_t* row = interlaced ? rows.data() + size_t(rowInfo.row_num) * rowBytes : rows.data();
        err = spng_decode_row(ctx_, row, rowBytes);
        if (!interlaced && (err == 0 || err == SPNG_EOI)) {
            ToBgraPremultiplied(row, ihdr.width);
            std::memcpy(target.data + size_t(rowInfo.row_num) * target.pitch, row, rowBytes);
            ++rowsDone;
        }
    } while (err == 0);

    if (interlaced) {
        if (err != SPNG_EOI)
            return false;
        for (uint32_t y = 0; y < ihdr.height; ++y) {
            uint8_t* row = rows.data() + size_t(y) * rowBytes;
            ToBgraPremultiplied(row, ihdr.width);
            std::memcpy(target.data + size_t(y) * target.pitch, row, rowBytes);
        }
        return true;
    }

    if (err == SPNG_EOI)
        return true;
    // Archivo truncado: se muestra lo decodificado y el resto queda transparente.
    if (rowsDone == 0)
        return false;
    for (uint32_t y = rowsDone; y < ihdr.height; ++y)
        std::memset(target.data + size_t(y) * target.pitch, 0, rowBytes);
    return true;
}
