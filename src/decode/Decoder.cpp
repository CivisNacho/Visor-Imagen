#include "decode/Decoder.h"

#include "decode/AvifDecoder.h"
#include "decode/GifDecoder.h"
#include "decode/JpegDecoder.h"
#include "decode/JxlImageDecoder.h"
#include "decode/PngDecoder.h"
#include "decode/SvgDecoder.h"
#include "decode/TiffDecoder.h"
#include "decode/WebpDecoder.h"
#include "decode/WicDecoder.h"
#include "isolation/DecodeHost.h"

#include <algorithm>
#include <cstring>

namespace {

// HEIF con HEVC: caja ftyp con alguna marca de HEIC/HEIF (AVIF se detecta antes).
bool IsHeif(std::span<const uint8_t> b) {
    if (b.size() < 16 || std::memcmp(b.data() + 4, "ftyp", 4) != 0)
        return false;
    const size_t box = std::min(b.size(), size_t((uint32_t(b[0]) << 24) | (b[1] << 16) | (b[2] << 8) | b[3]));
    for (size_t at = 8; at + 4 <= box; at += at == 8 ? 8 : 4) {  // marca mayor y compatibles
        for (const char* brand : {"heic", "heix", "heim", "heis", "hevc", "hevx", "hevm", "hevs", "mif1", "msf1"}) {
            if (std::memcmp(b.data() + at, brand, 4) == 0)
                return true;
        }
    }
    return false;
}

}  // namespace

std::unique_ptr<IDecoder> CreateDecoder(std::span<const uint8_t> bytes, HANDLE file, const std::stop_token& stop, bool dark) {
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
    // Formatos de mayor riesgo (parser propio, libheif, lunasvg): en el proceso aislado VisorDecode.exe.
    const bool psd = bytes.size() >= 4 && std::memcmp(bytes.data(), "8BPS", 4) == 0;
    if (psd || IsHeif(bytes))
        return file ? std::make_unique<IsolatedDecoder>(file, psd, stop) : nullptr;
    if (SvgDecoder::Probe(bytes))
        return file ? std::make_unique<IsolatedDecoder>(file, false, stop, dark) : nullptr;
    // Respaldo universal: TIFF, BMP, ICO, JPEG XR, DDS y los códecs instalados en el sistema.
    if (auto wic = WicDecoder::Create(bytes))
        return wic;
    // Variantes de TIFF que WIC no abre (YCbCr sin comprimir, CIELAB, 2–7 bits...): libtiff, aislado.
    if (TiffDecoder::Probe(bytes))
        return file ? std::make_unique<IsolatedDecoder>(file, false, stop) : nullptr;
    return nullptr;
}

bool IsSupportedExtension(std::wstring_view extension) {
    for (const wchar_t* known : {L"jpg", L"jpeg", L"jpe", L"jfif", L"png", L"apng", L"gif", L"webp", L"avif", L"jxl",
                                 L"heic", L"heif", L"hif", L"psd", L"psb", L"tif", L"tiff", L"bmp", L"dib", L"ico",
                                 L"jxr", L"wdp", L"dds", L"svg", L"svgz"}) {
        if (extension == known)
            return true;
    }
    return false;
}
