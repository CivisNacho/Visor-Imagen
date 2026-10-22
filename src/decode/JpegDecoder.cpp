#include "decode/JpegDecoder.h"

#include "decode/ColorManager.h"
#include "decode/Exif.h"

#include <turbojpeg.h>

#include <cstring>
#include <map>
#include <new>

JpegDecoder::JpegDecoder(std::span<const uint8_t> bytes) : bytes_(bytes), handle_(tj3Init(TJINIT_DECOMPRESS)) {
    if (!handle_)
        throw std::bad_alloc();
}

JpegDecoder::~JpegDecoder() {
    tj3Destroy(handle_);
}

// Recorre los segmentos hasta SOS: orientación EXIF (APP1), perfil ICC (APP2, en fragmentos) y Adobe (APP14).
void JpegDecoder::scanMarkers() {
    const auto b = bytes_;
    std::map<uint8_t, std::span<const uint8_t>> iccChunks;
    uint8_t iccCount = 0;
    size_t pos = 2;
    while (pos + 4 <= b.size() && b[pos] == 0xFF) {
        const uint8_t marker = b[pos + 1];
        if (marker == 0xFF) {  // relleno
            ++pos;
            continue;
        }
        if (marker == 0xDA || marker == 0xD9)  // SOS / EOI
            break;
        const size_t length = (size_t(b[pos + 2]) << 8) | b[pos + 3];
        if (length < 2 || pos + 2 + length > b.size())
            break;
        const auto segment = b.subspan(pos + 4, length - 2);
        if (marker == 0xE1 && segment.size() > 6 && std::memcmp(segment.data(), "Exif\0\0", 6) == 0) {
            orientation_ = ExifOrientationWithHeader(segment);
        } else if (marker == 0xE2 && segment.size() > 14 && std::memcmp(segment.data(), "ICC_PROFILE\0", 12) == 0) {
            iccCount = segment[13];
            iccChunks[segment[12]] = segment.subspan(14);
        } else if (marker == 0xEE && segment.size() >= 12 && std::memcmp(segment.data(), "Adobe", 5) == 0) {
            adobe_ = true;
        }
        pos += 2 + length;
    }
    // El perfil solo vale si están todos los fragmentos 1..count.
    if (iccCount > 0 && iccChunks.size() == iccCount && iccChunks.begin()->first == 1 &&
        iccChunks.rbegin()->first == iccCount) {
        for (const auto& [index, chunk] : iccChunks)
            icc_.insert(icc_.end(), chunk.begin(), chunk.end());
    }
}

bool JpegDecoder::readInfo(ImageInfo& info) {
    if (tj3DecompressHeader(handle_, bytes_.data(), bytes_.size()) != 0)
        return false;
    const int colorspace = tj3Get(handle_, TJPARAM_COLORSPACE);
    cmyk_ = colorspace == TJCS_CMYK || colorspace == TJCS_YCCK;

    const int width = tj3Get(handle_, TJPARAM_JPEGWIDTH);
    const int height = tj3Get(handle_, TJPARAM_JPEGHEIGHT);
    if (width <= 0 || height <= 0)
        return false;
    scanMarkers();
    info.width = uint32_t(width);
    info.height = uint32_t(height);
    info.hasAlpha = false;
    info.orientation = orientation_;
    info.format = cmyk_ ? L"JPEG CMYK" : L"JPEG";
    return true;
}

bool JpegDecoder::decompress(uint8_t* data, uint32_t pitch, int pixelFormat) {
    if (tj3Decompress8(handle_, bytes_.data(), bytes_.size(), data, int(pitch), pixelFormat) == 0)
        return true;
    // Un aviso (p. ej. archivo truncado) deja una imagen parcial que vale la pena mostrar.
    return tj3GetErrorCode(handle_) == TJERR_WARNING;
}

// Sin vía YUV: se midió (Fase 4) que la conversión SIMD de TurboJPEG es tan barata que decodificar
// a planos no gana tiempo, y la subida YUV añade ~10 ms en la primera imagen. La GPU solo convierte AVIF.
bool JpegDecoder::decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) {
    if (stop.stop_requested())
        return false;
    if (tj3SetScalingFactor(handle_, tjscalingfactor{1, int(denominator)}) != 0)
        return false;
    const uint32_t width = ScaledSize(uint32_t(tj3Get(handle_, TJPARAM_JPEGWIDTH)), denominator);
    const uint32_t height = ScaledSize(uint32_t(tj3Get(handle_, TJPARAM_JPEGHEIGHT)), denominator);
    const uint32_t stride = width * 4;

    if (cmyk_) {
        std::vector<uint8_t> cmyk(size_t(stride) * height);
        if (!decompress(cmyk.data(), stride, TJPF_CMYK))
            return false;
        const auto transform =
            ColorTransform::Create(icc_, adobe_ ? ColorInput::Cmyk8Inverted : ColorInput::Cmyk8);
        // Fila intermedia cacheable: lcms no escribe el alfa en conversiones desde CMYK.
        std::vector<uint8_t> row(stride, 0xFF);
        for (uint32_t y = 0; y < height; ++y) {
            const uint8_t* src = cmyk.data() + size_t(y) * stride;
            if (transform)
                transform->apply(src, stride, row.data(), stride, width, 1);
            else
                NaiveCmykToBgra(src, row.data(), width, adobe_);
            std::memcpy(target.data + size_t(y) * target.pitch, row.data(), stride);
        }
        return true;
    }

    const auto transform = ColorTransform::Create(icc_, ColorInput::Bgra8);
    if (!transform) {
        // Camino rápido: TurboJPEG escribe filas completas en orden y nunca lee el destino,
        // apto para write-combined. TJPF_BGRA garantiza alfa = 0xFF ("premultiplicado").
        return decompress(target.data, target.pitch, TJPF_BGRA);
    }
    std::vector<uint8_t> bgra(size_t(stride) * height);
    if (!decompress(bgra.data(), stride, TJPF_BGRA))
        return false;
    transform->apply(bgra.data(), stride, target.data, target.pitch, width, height);
    return true;
}
