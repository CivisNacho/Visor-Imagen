#pragma once

#include "decode/Decoder.h"

#include <cstring>
#include <memory>
#include <string>
#include <string_view>

namespace lunasvg {
class Document;
}

// SVG y SVGZ con lunasvg (ports/lunasvg), solo en el proceso aislado VisorDecode.exe. No tiene píxeles propios:
// decodeRegion() lo dibuja a la escala que haga falta, y readInfo() da su tamaño natural en píxeles CSS.
class SvgDecoder final : public IDecoder {
public:
    // Un documento XML cuyo elemento raíz es <svg>, en UTF-8 o UTF-16, o cualquier gzip (.svgz: ningún otro formato
    // de Visor lo usa, y si dentro no hay un SVG readInfo falla).
    static bool Probe(std::span<const uint8_t> bytes) {
        if (IsGzip(bytes))
            return true;
        const bool wide = bytes.size() >= 2 && ((bytes[0] == 0xFF && bytes[1] == 0xFE) || (bytes[0] == 0xFE && bytes[1] == 0xFF));
        if (!wide)
            return HasSvgRoot({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
        // Basta con el principio, y las marcas son ASCII.
        std::string narrow;
        for (size_t i = 2; i + 1 < bytes.size() && narrow.size() < 65536; i += 2)
            narrow.push_back(char(bytes[i + (bytes[0] == 0xFE ? 1 : 0)]));
        return HasSvgRoot(narrow);
    }

    SvgDecoder(std::span<const uint8_t> bytes, bool dark);
    ~SvgDecoder() override;

    bool readInfo(ImageInfo& info) override;
    bool decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) override;
    bool decodeRegion(const DecodeTarget& target, const VectorRegion& region, const std::stop_token& stop) override;
    bool keepsMoving() const override { return moves_; }

private:
    void choosePaper(ImageInfo& info);

    static bool IsGzip(std::span<const uint8_t> bytes) {
        return bytes.size() >= 18 && bytes[0] == 0x1F && bytes[1] == 0x8B && bytes[2] == 8;
    }

    static bool HasSvgRoot(std::string_view text) {
        const auto skipTo = [&](std::string_view mark) {
            const size_t at = text.find(mark);
            text.remove_prefix(at == std::string_view::npos ? text.size() : at + mark.size());
        };
        if (text.starts_with("\xEF\xBB\xBF"))
            text.remove_prefix(3);
        for (;;) {
            const size_t start = text.find_first_not_of(" \t\r\n");
            if (start == std::string_view::npos || text[start] != '<')
                return false;
            text.remove_prefix(start);
            if (text.starts_with("<?")) {
                skipTo("?>");
            } else if (text.starts_with("<!--")) {
                skipTo("-->");
            } else if (text.starts_with("<!DOCTYPE")) {
                const size_t inner = text.find_first_of("[>");  // las entidades de Illustrator van entre corchetes
                if (inner != std::string_view::npos && text[inner] == '[')
                    skipTo("]");
                skipTo(">");
            } else {
                break;
            }
        }
        std::string_view name = text.substr(1, text.find_first_of(" \t\r\n/>") - 1);
        if (const size_t prefix = name.find(':'); prefix != std::string_view::npos)
            name.remove_prefix(prefix + 1);
        return name == "svg";
    }

    std::span<const uint8_t> bytes_;
    std::unique_ptr<lunasvg::Document> document_;
    uint32_t width_ = 0, height_ = 0;
    double unitX_ = 1, unitY_ = 1;  // píxeles lógicos por unidad del documento
    bool dark_ = false;
    bool moves_ = false;
    std::vector<VectorRegion::Click> clicks_;  // los que ya ha recibido el documento
};
