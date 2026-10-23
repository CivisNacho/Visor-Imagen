#include "decode/Exif.h"

#include <windows.h>

#include <algorithm>
#include <cstring>

uint8_t ExifOrientation(std::span<const uint8_t> tiff) {
    if (tiff.size() < 8)
        return 1;
    const bool little = tiff[0] == 'I' && tiff[1] == 'I';
    if (!little && !(tiff[0] == 'M' && tiff[1] == 'M'))
        return 1;
    const auto read16 = [&](size_t at) -> uint32_t {
        return little ? tiff[at] | (tiff[at + 1] << 8) : (tiff[at] << 8) | tiff[at + 1];
    };
    const auto read32 = [&](size_t at) -> uint32_t {
        return little ? read16(at) | (read16(at + 2) << 16) : (read16(at) << 16) | read16(at + 2);
    };
    if (read16(2) != 42)
        return 1;

    const size_t ifd = read32(4);
    if (ifd > tiff.size() - 2)
        return 1;
    const uint32_t count = read16(ifd);
    for (uint32_t i = 0; i < count; ++i) {
        const size_t entry = ifd + 2 + size_t(i) * 12;
        if (entry + 12 > tiff.size())  // sin restar: con bloques de < 12 bytes, size - 12 se desbordaba
            return 1;
        constexpr uint32_t kOrientationTag = 0x0112;
        constexpr uint32_t kShort = 3;
        if (read16(entry) == kOrientationTag && read16(entry + 2) == kShort) {
            const uint32_t value = read16(entry + 8);
            return value >= 1 && value <= 8 ? uint8_t(value) : 1;
        }
    }
    return 1;
}

uint8_t ExifOrientationWithHeader(std::span<const uint8_t> data) {
    if (data.size() >= 6 && std::memcmp(data.data(), "Exif\0\0", 6) == 0)
        data = data.subspan(6);
    return ExifOrientation(data);
}

namespace {

// Lector de un bloque TIFF con comprobación de límites en cada acceso.
class Tiff {
public:
    explicit Tiff(std::span<const uint8_t> data) : d_(data) {
        ok_ = d_.size() >= 8 && ((d_[0] == 'I' && d_[1] == 'I') || (d_[0] == 'M' && d_[1] == 'M'));
        little_ = ok_ && d_[0] == 'I';
        ok_ = ok_ && u16(2) == 42;
    }
    bool ok() const { return ok_; }
    uint32_t u16(size_t at) const {
        if (at > d_.size() || d_.size() - at < 2)
            return 0;
        return little_ ? d_[at] | (d_[at + 1] << 8) : (d_[at] << 8) | d_[at + 1];
    }
    uint32_t u32(size_t at) const {
        if (at > d_.size() || d_.size() - at < 4)
            return 0;
        return little_ ? u16(at) | (u16(at + 2) << 16) : (u16(at) << 16) | u16(at + 2);
    }
    // Datos de una entrada de IFD: dentro de la propia entrada si caben en 4 bytes, si no en su offset.
    std::span<const uint8_t> value(size_t entry, size_t bytes) const {
        const size_t at = bytes <= 4 ? entry + 8 : u32(entry + 8);
        if (at > d_.size() || d_.size() - at < bytes)
            return {};
        return d_.subspan(at, bytes);
    }

    // Recorre las entradas de un IFD: visit(tag, type, count, entryOffset).
    template <typename Visit>
    void forEach(size_t ifd, Visit visit) const {
        const uint32_t count = std::min(u16(ifd), 1024u);
        for (uint32_t i = 0; i < count; ++i) {
            const size_t entry = ifd + 2 + size_t(i) * 12;
            if (entry + 12 > d_.size())
                return;
            visit(u16(entry), u16(entry + 2), u32(entry + 4), entry);
        }
    }

private:
    std::span<const uint8_t> d_;
    bool little_ = false;
    bool ok_ = false;
};

std::string Ascii(const Tiff& t, size_t entry, uint32_t count) {
    const auto bytes = t.value(entry, std::min<uint32_t>(count, 256));
    std::string text(bytes.begin(), bytes.end());
    text.erase(std::find(text.begin(), text.end(), '\0'), text.end());
    while (!text.empty() && text.back() == ' ')
        text.pop_back();
    return text;
}

// Un RATIONAL ocupa 8 bytes: nunca cabe en la entrada, siempre está en su offset.
double Rational(const Tiff& t, size_t entry) {
    const size_t offset = t.u32(entry + 8);
    const uint32_t numerator = t.u32(offset), denominator = t.u32(offset + 4);
    return denominator ? double(numerator) / denominator : 0;
}

}  // namespace

bool ParseExif(std::span<const uint8_t> tiff, ExifSummary& out) {
    const Tiff t(tiff);
    if (!t.ok())
        return false;
    uint32_t exifIfd = 0;
    t.forEach(t.u32(4), [&](uint32_t tag, uint32_t type, uint32_t count, size_t entry) {
        if (tag == 0x010F && type == 2)
            out.make = Ascii(t, entry, count);
        else if (tag == 0x0110 && type == 2)
            out.model = Ascii(t, entry, count);
        else if (tag == 0x0132 && type == 2 && out.dateTaken.empty())
            out.dateTaken = Ascii(t, entry, count);
        else if (tag == 0x8769 && (type == 4 || type == 13))
            exifIfd = t.u32(entry + 8);
    });
    if (exifIfd) {
        t.forEach(exifIfd, [&](uint32_t tag, uint32_t type, uint32_t count, size_t entry) {
            if (tag == 0x829A && type == 5)
                out.exposure = Rational(t, entry);
            else if (tag == 0x829D && type == 5)
                out.fNumber = Rational(t, entry);
            else if (tag == 0x920A && type == 5)
                out.focal = Rational(t, entry);
            else if (tag == 0x8827 && type == 3)
                out.iso = t.u16(entry + 8);
            else if (tag == 0x9003 && type == 2)
                out.dateTaken = Ascii(t, entry, count);
            else if (tag == 0xA434 && type == 2)
                out.lens = Ascii(t, entry, count);
        });
    }
    return !out.make.empty() || !out.model.empty() || !out.dateTaken.empty() || out.exposure > 0;
}

bool FindExif(std::span<const uint8_t> file, ExifSummary& out) {
    // TIFF propiamente dicho.
    if (ParseExif(file.first(std::min<size_t>(file.size(), 64u << 20)), out))
        return true;
    // "Exif\0\0" + cabecera TIFF (JPEG APP1, WebP, HEIC/AVIF), al principio o al final del archivo.
    static const uint8_t marker[] = {'E', 'x', 'i', 'f', 0, 0};
    const size_t head = std::min<size_t>(file.size(), 8u << 20);
    const size_t tailStart = file.size() > (1u << 20) ? std::max(head, file.size() - (1u << 20)) : file.size();
    for (const auto region : {file.first(head), file.subspan(tailStart)}) {
        auto it = region.begin();
        while ((it = std::search(it, region.end(), std::begin(marker), std::end(marker))) != region.end()) {
            const auto tiff = file.subspan(size_t(&*it - file.data()) + 6);
            if (ParseExif(tiff, out))
                return true;
            ++it;
        }
    }
    // PNG: chunk eXIf con el TIFF directamente.
    static const uint8_t chunk[] = {'e', 'X', 'I', 'f'};
    const auto region = file.first(head);
    const auto it = std::search(region.begin(), region.end(), std::begin(chunk), std::end(chunk));
    return it != region.end() && ParseExif(file.subspan(size_t(&*it - file.data()) + 4), out);
}

bool SafeFindExif(std::span<const uint8_t> file, ExifSummary& out) {
    __try {
        return FindExif(file, out);
    } __except (GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

std::vector<MpfImage> MpfImages(std::span<const uint8_t> file) {
    std::vector<MpfImage> images;
    if (file.size() < 4 || file[0] != 0xFF || file[1] != 0xD8)
        return images;
    // Segmento APP2 "MPF\0" entre las cabeceras (antes de SOS).
    size_t tiff = 0, tiffEnd = 0;
    for (size_t pos = 2; pos + 4 <= file.size() && file[pos] == 0xFF;) {
        const uint8_t marker = file[pos + 1];
        if (marker == 0xFF) {
            ++pos;
            continue;
        }
        if (marker == 0xDA || marker == 0xD9)
            break;
        const size_t length = (size_t(file[pos + 2]) << 8) | file[pos + 3];
        if (length < 2 || pos + 2 + length > file.size())
            break;
        if (marker == 0xE2 && length >= 2 + 4 + 8 && std::memcmp(&file[pos + 4], "MPF\0", 4) == 0) {
            tiff = pos + 8;
            tiffEnd = pos + 2 + length;
            break;
        }
        pos += 2 + length;
    }
    if (!tiff)
        return images;

    // Cabecera TIFF propia del MPF: los desplazamientos del índice y de las imágenes son relativos a ella.
    const bool little = file[tiff] == 'I' && file[tiff + 1] == 'I';
    if (!little && !(file[tiff] == 'M' && file[tiff + 1] == 'M'))
        return images;
    bool valid = true;
    const auto read = [&](size_t at, size_t bytes, size_t end) -> uint32_t {
        if (at < tiff || at + bytes > end) {
            valid = false;
            return 0;
        }
        uint32_t value = 0;
        for (size_t i = 0; i < bytes; ++i)
            value |= uint32_t(file[at + (little ? i : bytes - 1 - i)]) << (8 * i);
        return value;
    };
    const size_t ifd = tiff + read(tiff + 4, 4, tiffEnd);
    const uint32_t tags = read(ifd, 2, tiffEnd);
    uint32_t count = 0, entries = 0, entriesBytes = 0;
    for (uint32_t i = 0; valid && i < tags && i < 64; ++i) {
        const size_t tag = ifd + 2 + size_t(i) * 12;
        const uint32_t id = read(tag, 2, tiffEnd);
        if (id == 0xB001)  // NumberOfImages (LONG)
            count = read(tag + 8, 4, tiffEnd);
        else if (id == 0xB002) {  // MPEntry: 16 bytes por imagen
            entriesBytes = read(tag + 4, 4, tiffEnd);
            entries = read(tag + 8, 4, tiffEnd);
        }
    }
    if (!valid || count < 2 || count > 32 || entriesBytes < 16ull * count)
        return images;
    // La primera entrada es la imagen principal (desplazamiento 0); las demás, vistas previas o estéreo.
    for (uint32_t i = 1; i < count; ++i) {
        const size_t entry = tiff + size_t(entries) + size_t(i) * 16;
        const uint32_t attribute = read(entry, 4, tiffEnd);
        const uint32_t size = read(entry + 4, 4, tiffEnd);
        const uint32_t offset = read(entry + 8, 4, tiffEnd);
        if (!valid)
            return images;
        const size_t start = tiff + size_t(offset);
        if (offset == 0 || size < 4 || start + size > file.size() || file[start] != 0xFF || file[start + 1] != 0xD8)
            continue;
        images.push_back({file.subspan(start, size), attribute & 0xFFFFFF});
    }
    return images;
}
