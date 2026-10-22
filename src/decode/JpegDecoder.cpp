#include "decode/JpegDecoder.h"

#include <turbojpeg.h>

#include <new>

JpegDecoder::JpegDecoder(std::span<const uint8_t> bytes) : bytes_(bytes), handle_(tj3Init(TJINIT_DECOMPRESS)) {
    if (!handle_)
        throw std::bad_alloc();
}

JpegDecoder::~JpegDecoder() {
    tj3Destroy(handle_);
}

bool JpegDecoder::readInfo(ImageInfo& info) {
    if (tj3DecompressHeader(handle_, bytes_.data(), bytes_.size()) != 0)
        return false;
    // CMYK/YCCK necesita gestión de color (lcms2): fase 3.
    const int colorspace = tj3Get(handle_, TJPARAM_COLORSPACE);
    if (colorspace == TJCS_CMYK || colorspace == TJCS_YCCK)
        return false;

    const int width = tj3Get(handle_, TJPARAM_JPEGWIDTH);
    const int height = tj3Get(handle_, TJPARAM_JPEGHEIGHT);
    if (width <= 0 || height <= 0)
        return false;
    info.width = uint32_t(width);
    info.height = uint32_t(height);
    info.hasAlpha = false;
    info.format = L"JPEG";
    return true;
}

bool JpegDecoder::decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) {
    if (stop.stop_requested())
        return false;
    if (tj3SetScalingFactor(handle_, tjscalingfactor{1, int(denominator)}) != 0)
        return false;
    // TurboJPEG escribe filas completas en orden y nunca lee el destino: apto para write-combined.
    // TJPF_BGRA garantiza alfa = 0xFF, que ya es "premultiplicado".
    if (tj3Decompress8(handle_, bytes_.data(), bytes_.size(), target.data, int(target.pitch), TJPF_BGRA) == 0)
        return true;
    // Un aviso (p. ej. archivo truncado) deja una imagen parcial que vale la pena mostrar.
    return tj3GetErrorCode(handle_) == TJERR_WARNING;
}
