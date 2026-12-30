#include "decode/SvgDecoder.h"

#include <lunasvg.h>
#include <windows.h>
#include <zlib.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace {

constexpr size_t kMaxInflated = size_t(512) << 20;  // un .svgz de pocos KB puede declarar gigabytes
constexpr double kMinSide = 16;      // un documento de 1×1 no se podría ampliar lo bastante para verlo
constexpr double kMaxSide = 65536;   // más allá, las coordenadas en coma flotante pierden los píxeles

bool Inflate(std::span<const uint8_t> bytes, std::string& text) {
    z_stream stream{};
    if (inflateInit2(&stream, 16 + MAX_WBITS) != Z_OK)
        return false;
    stream.next_in = const_cast<Bytef*>(bytes.data());
    stream.avail_in = uInt(std::min<size_t>(bytes.size(), UINT_MAX));
    int result = Z_OK;
    while (result == Z_OK && text.size() < kMaxInflated) {
        const size_t used = text.size();
        text.resize(used + std::clamp<size_t>(used, 64 << 10, 16 << 20));
        stream.next_out = reinterpret_cast<Bytef*>(text.data() + used);
        stream.avail_out = uInt(text.size() - used);
        result = inflate(&stream, Z_NO_FLUSH);
        text.resize(text.size() - stream.avail_out);
    }
    inflateEnd(&stream);
    return result == Z_STREAM_END;
}

std::string ToUtf8(std::wstring_view wide) {
    std::string text(size_t(WideCharToMultiByte(CP_UTF8, 0, wide.data(), int(wide.size()), nullptr, 0, nullptr, nullptr)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), int(wide.size()), text.data(), int(text.size()), nullptr, nullptr);
    return text;
}

// lunasvg solo lee UTF-8. false si ya lo es (o no hace falta copiarlo).
bool Convert(std::string_view text, std::string& utf8) {
    if (text.size() < 2 || text.size() > INT_MAX)
        return false;
    const bool little = text.starts_with("\xFF\xFE"), big = text.starts_with("\xFE\xFF");
    if (little || big) {
        std::wstring wide(text.size() / 2 - 1, L'\0');
        std::memcpy(wide.data(), text.data() + 2, wide.size() * 2);
        if (big)
            std::ranges::transform(wide, wide.begin(), [](wchar_t c) { return wchar_t(_byteswap_ushort(c)); });
        utf8 = ToUtf8(wide);
        return true;
    }
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), int(text.size()), nullptr, 0))
        return false;
    // Programas antiguos: Latin-1 o su ampliación de Windows.
    std::wstring wide(text.size(), L'\0');
    wide.resize(size_t(MultiByteToWideChar(1252, 0, text.data(), int(text.size()), wide.data(), int(wide.size()))));
    utf8 = ToUtf8(wide);
    return true;
}

}  // namespace

SvgDecoder::SvgDecoder(std::span<const uint8_t> bytes) : bytes_(bytes) {}
SvgDecoder::~SvgDecoder() = default;

bool SvgDecoder::readInfo(ImageInfo& info) {
    std::string inflated, utf8;
    std::string_view text(reinterpret_cast<const char*>(bytes_.data()), bytes_.size());
    if (IsGzip(bytes_)) {
        if (!Inflate(bytes_, inflated))
            return false;
        text = inflated;
    }
    if (Convert(text, utf8))
        text = utf8;
    if (text.starts_with("\xEF\xBB\xBF"))
        text.remove_prefix(3);
    document_ = lunasvg::Document::loadFromData(text.data(), text.size());
    if (!document_)
        return false;
    document_->updateLayout();

    double width = document_->width(), height = document_->height();
    if (!(width > 0 && height > 0 && std::isfinite(width) && std::isfinite(height)))
        width = 300, height = 150;  // sin tamaño ni contenido: el que le dan los navegadores
    const double side = std::max(width, height);
    const double scale = side < kMinSide ? kMinSide / side : side > kMaxSide ? kMaxSide / side : 1.0;
    // Un tamaño con decimales se ajusta al píxel, como hacen los navegadores: bordes nítidos al 100 %.
    width_ = uint32_t(std::max(1.0, std::round(width * scale)));
    height_ = uint32_t(std::max(1.0, std::round(height * scale)));
    unitX_ = width_ / width;
    unitY_ = height_ / height;
    info.width = width_;
    info.height = height_;
    info.hasAlpha = true;
    info.vector = true;
    choosePaper(info);
    info.format = L"SVG";
    return true;
}

// En SVG el color por defecto es el negro, y casi todos se dibujan pensando en una página blanca. Con una versión
// diminuta se mira, para cada tema, qué se pierde más: lo que no contrasta con el fondo del visor o con la hoja.
void SvgDecoder::choosePaper(ImageInfo& info) {
    constexpr double kSide = 96;
    const double scale = kSide / std::max(width_, height_);
    VectorRegion region;
    region.width = uint32_t(std::max(1.0, std::round(width_ * scale)));
    region.height = uint32_t(std::max(1.0, std::round(height_ * scale)));
    region.scaleX = double(region.width) / width_;
    region.scaleY = double(region.height) / height_;
    std::vector<uint8_t> pixels(size_t(region.width) * region.height * 4);
    if (!decodeRegion({pixels.data(), region.width * 4}, region, {}))
        return;
    constexpr double kDark = 0.014, kLight = 0.896;  // luminancia de #202020 y #F3F3F3, los fondos del visor
    // Contraste (WCAG) con el que algo se distingue: sobre lo claro basta menos, que un amarillo ahí es lo previsto.
    constexpr double kVisibleOnDark = 2, kVisibleOnLight = 1.25;
    const auto contrast = [](double a, double b) { return (std::max(a, b) + 0.05) / (std::min(a, b) + 0.05); };
    double total = 0, lostOnDark = 0, lostOnLight = 0, lostOnWhite = 0;
    for (size_t i = 0; i < pixels.size(); i += 4) {
        const double alpha = pixels[i + 3];
        if (alpha == 0)
            continue;
        total += alpha;
        const auto linear = [&](size_t channel) { return std::pow(pixels[i + channel] / alpha, 2.2); };
        const double light = 0.0722 * linear(0) + 0.7152 * linear(1) + 0.2126 * linear(2);
        if (contrast(light, kDark) < kVisibleOnDark)
            lostOnDark += alpha;
        if (contrast(light, kLight) < kVisibleOnLight)
            lostOnLight += alpha;
        if (contrast(light, 1) < kVisibleOnLight)
            lostOnWhite += alpha;
    }
    info.paperOnDark = lostOnDark > lostOnWhite;
    // En el tema claro, solo lo pensado para fondo oscuro: casi todo claro y sin apenas trazos oscuros. Los detalles
    // blancos dentro de un dibujo hecho para una página blanca no cuentan.
    info.paperOnLight = lostOnLight > total / 2 && lostOnDark < lostOnLight * 0.05;
}

bool SvgDecoder::decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) {
    VectorRegion region;
    region.width = ScaledSize(width_, denominator);
    region.height = ScaledSize(height_, denominator);
    region.scaleX = double(region.width) / width_;
    region.scaleY = double(region.height) / height_;
    return decodeRegion(target, region, stop);
}

bool SvgDecoder::decodeRegion(const DecodeTarget& target, const VectorRegion& region, const std::stop_token&) {
    // El destino es memoria normal (la sección compartida con el visor): se dibuja directamente en ella.
    lunasvg::Bitmap bitmap(target.data, int(region.width), int(region.height), int(target.pitch));
    if (!document_ || bitmap.isNull())
        return false;
    bitmap.clear(0);
    document_->render(bitmap, lunasvg::Matrix(float(region.scaleX * unitX_), 0, 0, float(region.scaleY * unitY_),
                                              float(-region.x * region.scaleX), float(-region.y * region.scaleY)));
    return true;
}
