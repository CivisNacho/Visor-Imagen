#include "decode/PsdDecoder.h"

#include "decode/ColorManager.h"

#include <turbojpeg.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <execution>
#include <memory>
#include <numeric>

namespace {

// Lector big-endian con comprobación de límites: tras el primer fallo todo devuelve 0 y ok() es false.
class Reader {
public:
    explicit Reader(std::span<const uint8_t> bytes, size_t position = 0) : bytes_(bytes), pos_(position) {
        ok_ = position <= bytes.size();
    }
    bool ok() const { return ok_; }
    size_t pos() const { return pos_; }
    std::span<const uint8_t> take(uint64_t count) {
        if (!ok_ || count > bytes_.size() - pos_) {
            ok_ = false;
            return {};
        }
        const auto span = bytes_.subspan(pos_, size_t(count));
        pos_ += size_t(count);
        return span;
    }
    void skip(uint64_t count) { take(count); }
    void seek(uint64_t position) {
        if (!ok_ || position > bytes_.size())
            ok_ = false;
        else
            pos_ = size_t(position);
    }
    uint64_t be(size_t count) {
        uint64_t value = 0;
        for (uint8_t byte : take(count))
            value = (value << 8) | byte;
        return value;
    }
    uint32_t u8() { return uint32_t(be(1)); }
    uint32_t u16() { return uint32_t(be(2)); }
    uint32_t u32() { return uint32_t(be(4)); }
    uint64_t u64() { return be(8); }

private:
    std::span<const uint8_t> bytes_;
    size_t pos_;
    bool ok_;
};

enum Mode : uint32_t { kBitmap = 0, kGray = 1, kIndexed = 2, kRgb = 3, kCmyk = 4, kMultichannel = 7, kDuotone = 8, kLab = 9 };

uint32_t BaseChannels(uint32_t mode) {
    return mode == kRgb || mode == kLab ? 3 : mode == kCmyk ? 4 : 1;
}

// PackBits. Si la entrada se agota antes de llenar la fila, el resto queda a cero.
void UnpackBits(std::span<const uint8_t> in, uint8_t* out, size_t size) {
    size_t i = 0, o = 0;
    while (o < size && i < in.size()) {
        const int n = int8_t(in[i++]);
        if (n >= 0) {
            const size_t count = std::min({size_t(n) + 1, size - o, in.size() - i});
            std::memcpy(out + o, in.data() + i, count);
            i += count;
            o += count;
        } else if (n != -128) {
            if (i >= in.size())
                break;
            const size_t count = std::min(size_t(1 - n), size - o);
            std::memset(out + o, in[i++], count);
            o += count;
        }
    }
    if (o < size)
        std::memset(out + o, 0, size - o);
}

}  // namespace

bool PsdDecoder::readInfo(ImageInfo& info) {
    Reader r(bytes_);
    r.skip(4);
    const uint32_t version = r.u16();
    r.skip(6);
    channels_ = r.u16();
    height_ = r.u32();
    width_ = r.u32();
    depth_ = r.u16();
    mode_ = r.u16();
    psb_ = version == 2;
    const uint32_t maxSide = psb_ ? 300000 : 30000;
    if (!r.ok() || (version != 1 && version != 2) || channels_ < 1 || channels_ > 56 || width_ == 0 || height_ == 0 ||
        width_ > maxSide || height_ > maxSide)
        return false;
    if (depth_ != 1 && depth_ != 8 && depth_ != 16 && depth_ != 32)
        return false;
    if ((mode_ == kBitmap) != (depth_ == 1))
        return false;
    if (mode_ != kBitmap && mode_ != kGray && mode_ != kIndexed && mode_ != kRgb && mode_ != kCmyk &&
        mode_ != kMultichannel && mode_ != kDuotone && mode_ != kLab)
        return false;
    const uint32_t base = BaseChannels(mode_);
    if (channels_ < base)
        return false;

    palette_ = r.take(r.u32());  // datos del modo de color (paleta en Indexado)

    // Recursos: perfil ICC (1039), miniatura JPEG (1036) y si la compuesta es real (1057).
    const uint32_t resourcesLength = r.u32();
    const uint64_t resourcesEnd = uint64_t(r.pos()) + resourcesLength;
    bool realMergedData = true;
    while (r.ok() && r.pos() + 12 <= resourcesEnd) {
        const auto signature = r.take(4);
        if (!r.ok() || std::memcmp(signature.data(), "8BIM", 4) != 0)
            break;
        const uint32_t id = r.u16();
        const uint32_t nameLength = r.u8();
        r.skip(nameLength + ((nameLength + 1) & 1));  // cadena Pascal rellenada a longitud par
        const uint32_t size = r.u32();
        const auto data = r.take(size);
        r.skip(size & 1);
        if (!r.ok())
            break;
        if (id == 1039) {
            icc_ = data;
        } else if (id == 1036 && data.size() > 28) {
            Reader thumbnail(data);
            if (thumbnail.u32() == 1)  // kJpegRGB
                thumbnail_ = data.subspan(28);
        } else if (id == 1057 && data.size() >= 5) {
            realMergedData = data[4] != 0;
        }
    }
    r.seek(resourcesEnd);

    // Capas y máscaras: solo importa el signo del número de capas. Negativo = el primer canal
    // extra es la transparencia de la compuesta (si no, los canales extra son máscaras del usuario).
    const uint64_t layersLength = psb_ ? r.u64() : r.u32();
    const uint64_t layersStart = r.pos();
    int layerCount = 0;
    if (layersLength >= (psb_ ? 10u : 6u)) {
        const uint64_t infoLength = psb_ ? r.u64() : r.u32();
        if (infoLength >= 2)
            layerCount = int16_t(r.u16());
    }
    r.seek(layersStart + layersLength);
    compression_ = r.u16();
    data_ = r.pos();

    alpha_ = layerCount < 0 && channels_ > base && mode_ != kMultichannel;
    used_ = base + (alpha_ ? 1 : 0);
    rowBytes_ = depth_ == 1 ? (size_t(width_) + 7) / 8 : size_t(width_) * depth_ / 8;

    bool composite = r.ok() && realMergedData && (compression_ == 0 || compression_ == 1);
    if (composite && compression_ == 1) {
        // Longitudes de todas las filas de todos los canales y, a continuación, los datos.
        const size_t entry = psb_ ? 4 : 2;
        const uint64_t rows = uint64_t(channels_) * height_;
        Reader counts(bytes_, data_);
        uint64_t position = uint64_t(data_) + rows * entry;
        if (position > bytes_.size()) {
            composite = false;
        } else {
            rowOffsets_.resize(size_t(used_) * height_ + 1);
            for (uint64_t i = 0; i < uint64_t(used_) * height_; ++i) {
                rowOffsets_[i] = position;
                position += counts.be(entry);
            }
            rowOffsets_.back() = position;
        }
    }

    if (!composite && !thumbnail_.empty()) {
        tjhandle tj = tj3Init(TJINIT_DECOMPRESS);
        if (tj && tj3DecompressHeader(tj, thumbnail_.data(), thumbnail_.size()) == 0) {
            thumbWidth_ = uint32_t(std::max(0, tj3Get(tj, TJPARAM_JPEGWIDTH)));
            thumbHeight_ = uint32_t(std::max(0, tj3Get(tj, TJPARAM_JPEGHEIGHT)));
        }
        tj3Destroy(tj);
        useThumbnail_ = thumbWidth_ > 0 && thumbHeight_ > 0;
    }
    if (!composite && !useThumbnail_)
        return false;

    info.width = useThumbnail_ ? thumbWidth_ : width_;
    info.height = useThumbnail_ ? thumbHeight_ : height_;
    info.hasAlpha = alpha_ && !useThumbnail_;
    info.format = psb_ ? L"PSB" : L"PSD";
    return true;
}

bool PsdDecoder::readRow(uint32_t channel, uint32_t y, std::vector<uint8_t>& line, const uint8_t*& row) const {
    const size_t size = bytes_.size();
    if (compression_ == 0) {
        const uint64_t offset = uint64_t(data_) + (uint64_t(channel) * height_ + y) * rowBytes_;
        if (offset + rowBytes_ <= size) {
            row = bytes_.data() + offset;
            return true;
        }
        // Archivo truncado: lo que haya, y el resto a cero.
        std::fill(line.begin(), line.end(), uint8_t(0));
        if (offset < size)
            std::memcpy(line.data(), bytes_.data() + offset, size_t(size - offset));
        row = line.data();
        return false;
    }
    const size_t index = size_t(channel) * height_ + y;
    const uint64_t begin = std::min<uint64_t>(rowOffsets_[index], size);
    const uint64_t end = std::clamp<uint64_t>(rowOffsets_[index + 1], begin, size);
    UnpackBits(bytes_.subspan(size_t(begin), size_t(end - begin)), line.data(), rowBytes_);
    row = line.data();
    return true;
}

bool PsdDecoder::decodeThumbnail(const DecodeTarget& target) const {
    tjhandle tj = tj3Init(TJINIT_DECOMPRESS);
    if (!tj)
        return false;
    const bool ok = tj3DecompressHeader(tj, thumbnail_.data(), thumbnail_.size()) == 0 &&
                    uint32_t(tj3Get(tj, TJPARAM_JPEGWIDTH)) == thumbWidth_ &&
                    uint32_t(tj3Get(tj, TJPARAM_JPEGHEIGHT)) == thumbHeight_ &&
                    (tj3Decompress8(tj, thumbnail_.data(), thumbnail_.size(), target.data, int(target.pitch), TJPF_BGRA) == 0 ||
                     tj3GetErrorCode(tj) == TJERR_WARNING);
    tj3Destroy(tj);
    return ok;
}

bool PsdDecoder::decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) {
    if (useThumbnail_)
        return denominator == 1 && decodeThumbnail(target);
    const uint32_t outWidth = ScaledSize(width_, denominator);
    const uint32_t outHeight = ScaledSize(height_, denominator);

    std::unique_ptr<ColorTransform> transform;  // compartida entre hilos (creada sin caché)
    if (mode_ == kRgb)
        transform = ColorTransform::Create(icc_, ColorInput::Rgba8);
    else if (mode_ == kCmyk)
        transform = ColorTransform::Create(icc_, ColorInput::Cmyk8Inverted);  // PSD guarda el CMYK invertido
    else if (mode_ == kLab)
        transform = ColorTransform::CreateLab();

    // Bloques de filas en paralelo: con RLE cada fila se localiza por su desplazamiento, así que
    // son independientes. Cada hilo escribe filas enteras y distintas del destino.
    constexpr uint32_t kBlockRows = 64;
    std::vector<uint32_t> blocks((outHeight + kBlockRows - 1) / kBlockRows);
    std::iota(blocks.begin(), blocks.end(), 0u);
    std::atomic<bool> cancelled = false;
    const auto work = [&](uint32_t block) {
        if (cancelled || stop.stop_requested()) {
            cancelled = true;
            return;
        }
        const uint32_t first = block * kBlockRows;
        const uint32_t last = std::min(outHeight, first + kBlockRows);
        RowBuffers buffers(used_, rowBytes_, outWidth);
        for (uint32_t oy = first; oy < last; ++oy) {
            convertRow(std::min(height_ - 1, oy * denominator), denominator, outWidth, transform.get(), buffers);
            std::memcpy(target.data + size_t(oy) * target.pitch, buffers.out.data(), buffers.out.size());
        }
    };
    // La vista previa (1 de cada N filas) va en un hilo: así no le quita CPU a la completa, que corre a la vez.
    if (denominator == 1)
        std::for_each(std::execution::par, blocks.begin(), blocks.end(), work);
    else
        std::for_each(blocks.begin(), blocks.end(), work);
    return !cancelled;
}

PsdDecoder::RowBuffers::RowBuffers(uint32_t channels, size_t rowBytes, uint32_t outWidth)
    : lines(channels, std::vector<uint8_t>(rowBytes)), channel(channels, std::vector<uint8_t>(outWidth)),
      source(size_t(outWidth) * 4), out(size_t(outWidth) * 4) {}

// Un canal de la fila → 8 bits por píxel de salida, con un bucle especializado por profundidad.
// 32 bits es luz lineal; el alfa, en cambio, es lineal por definición.
void PsdDecoder::extract(const uint8_t* row, uint8_t* out, uint32_t outWidth, uint32_t step, bool isAlpha) const {
    const auto source = [&](uint32_t ox) { return std::min(width_ - 1, ox * step); };
    switch (depth_) {
    case 8:
        if (step == 1) {
            std::memcpy(out, row, outWidth);
        } else {
            for (uint32_t ox = 0; ox < outWidth; ++ox)
                out[ox] = row[source(ox)];
        }
        break;
    case 16:
        for (uint32_t ox = 0; ox < outWidth; ++ox) {
            const uint8_t* p = row + size_t(source(ox)) * 2;
            out[ox] = uint8_t(((uint32_t(p[0]) << 8 | p[1]) + 128) / 257);
        }
        break;
    case 1:  // Bitmap: 1 = negro
        for (uint32_t ox = 0; ox < outWidth; ++ox) {
            const uint32_t x = source(ox);
            out[ox] = ((row[x >> 3] >> (7 - (x & 7))) & 1) ? 0 : 255;
        }
        break;
    default:
        for (uint32_t ox = 0; ox < outWidth; ++ox) {
            const uint8_t* q = row + size_t(source(ox)) * 4;
            const float value = std::bit_cast<float>(uint32_t(q[0]) << 24 | uint32_t(q[1]) << 16 | uint32_t(q[2]) << 8 | q[3]);
            out[ox] = isAlpha ? (value > 0 ? uint8_t(std::min(value, 1.0f) * 255 + 0.5f) : 0) : LinearToSrgb8(value);
        }
        break;
    }
}

// Fila y de la imagen → buffers.out en BGRA premultiplicado.
void PsdDecoder::convertRow(uint32_t y, uint32_t step, uint32_t outWidth, const ColorTransform* transform,
                            RowBuffers& b) const {
    const uint32_t base = BaseChannels(mode_);
    for (uint32_t c = 0; c < used_; ++c) {
        const uint8_t* row = nullptr;
        readRow(c, y, b.lines[c], row);
        extract(row, b.channel[c].data(), outWidth, step, alpha_ && c == base);
    }
    const auto& ch = b.channel;
    const uint8_t* alpha = alpha_ ? ch[base].data() : nullptr;
    uint8_t* src = b.source.data();
    uint8_t* out = b.out.data();

    switch (mode_) {
    case kRgb:
        for (uint32_t x = 0; x < outWidth; ++x) {
            uint8_t* px = src + size_t(x) * 4;
            px[0] = ch[0][x], px[1] = ch[1][x], px[2] = ch[2][x], px[3] = alpha ? alpha[x] : 255;
        }
        break;
    case kCmyk:
        for (uint32_t x = 0; x < outWidth; ++x) {
            uint8_t* px = src + size_t(x) * 4;
            px[0] = ch[0][x], px[1] = ch[1][x], px[2] = ch[2][x], px[3] = ch[3][x];
        }
        break;
    case kLab:
        for (uint32_t x = 0; x < outWidth; ++x) {
            uint8_t* lab = src + size_t(x) * 3;
            lab[0] = ch[0][x], lab[1] = ch[1][x], lab[2] = ch[2][x];
        }
        break;
    case kIndexed: {
        const bool hasPalette = palette_.size() >= 768;
        for (uint32_t x = 0; x < outWidth; ++x) {
            const uint8_t i = ch[0][x];
            uint8_t* px = src + size_t(x) * 4;
            px[0] = hasPalette ? palette_[i] : i;
            px[1] = hasPalette ? palette_[256 + i] : i;
            px[2] = hasPalette ? palette_[512 + i] : i;
            px[3] = 255;
        }
        break;
    }
    default:  // gris, duotono (su compuesta es gris), multicanal (primer canal), bitmap
        for (uint32_t x = 0; x < outWidth; ++x) {
            uint8_t* px = src + size_t(x) * 4;
            px[0] = px[1] = px[2] = ch[0][x], px[3] = alpha ? alpha[x] : 255;
        }
        break;
    }

    if (mode_ == kCmyk || mode_ == kLab) {
        if (transform) {
            transform->apply(src, outWidth * (mode_ == kLab ? 3 : 4), out, outWidth * 4, outWidth, 1);
        } else if (mode_ == kCmyk) {
            NaiveCmykToBgra(src, out, outWidth, true);
        } else {  // Lab sin lcms: solo luminancia
            for (uint32_t x = 0; x < outWidth; ++x)
                std::memset(out + size_t(x) * 4, src[size_t(x) * 3], 3);
        }
        for (uint32_t x = 0; x < outWidth; ++x)
            out[size_t(x) * 4 + 3] = alpha ? alpha[x] : 255;
    } else if (transform) {
        transform->apply(src, outWidth * 4, out, outWidth * 4, outWidth, 1);
    } else {
        for (uint32_t x = 0; x < outWidth; ++x) {
            const uint8_t* s = src + size_t(x) * 4;
            uint8_t* d = out + size_t(x) * 4;
            d[0] = s[2], d[1] = s[1], d[2] = s[0], d[3] = s[3];
        }
    }
    PremultiplyBgra(out, outWidth);
}
