#include "decode/JpegSplit.h"

#include "decode/Parallel.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <optional>

namespace {

#ifdef VISOR_FUZZ
// El fuzzer llega a esta vía con archivos pequeños.
constexpr size_t kMinScanBytes = 256;
constexpr size_t kMinPieceBytes = 32;
#else
// Con menos datos, repartirlos y leerlos dos veces no compensa.
constexpr size_t kMinScanBytes = 256 * 1024;
// Cada trozo tiene que ser mucho más largo que lo que tarda en resincronizarse el código.
constexpr size_t kMinPieceBytes = 16 * 1024;
#endif
constexpr uint32_t kCheckpointMcus = 16;  // cada cuántas MCU se apunta la posición
constexpr uint32_t kMaxBlocks = 10;       // por MCU, según la norma

uint64_t LoadBe64(const uint8_t* p) {
    uint64_t v;
    std::memcpy(&v, p, 8);
    return _byteswap_uint64(v);
}

// Tabla Huffman. En `fast`, por los primeros 11 bits: los bits del código y su valor (6 bajos) y, encima, cuánto se
// avanza en el bloque (AC) o los bits del valor (DC); 0 si el código es más largo o no existe.
struct HuffmanTable {
    static constexpr int kFastBits = 11;
    static constexpr uint16_t kEndOfBlock = 128;  // avance: más allá de cualquier posición del bloque

    std::array<uint16_t, 1 << kFastBits> fast{};
    std::array<int32_t, 18> maxCode{};  // por longitud, alineado a 16 bits; -1 si no hay
    std::array<int32_t, 17> offset{};
    std::array<uint8_t, 256> symbols{};
    std::array<uint16_t, 256> code{};
    std::array<uint8_t, 256> length{};  // por símbolo; 0 si no está en la tabla
    bool dc = false, defined = false;

    uint16_t entry(uint8_t symbol, int bits) const {
        const int size = symbol & 15, run = symbol >> 4;
        const int advance = dc ? symbol : size ? run + 1 : run == 15 ? 16 : kEndOfBlock;
        return uint16_t((advance << 6) | (bits + (dc ? symbol : size)));
    }

    bool build(const uint8_t* counts, const uint8_t* values, bool isDc) {
        *this = {};
        dc = isDc;
        int next = 0, index = 0;
        for (int bits = 1; bits <= 16; ++bits) {
            offset[bits] = index - next;
            for (int i = 0; i < counts[bits - 1]; ++i, ++next, ++index) {
                if (next >= (1 << bits) || (dc && values[index] > 15))
                    return false;
                const uint8_t symbol = values[index];
                symbols[index] = symbol;
                code[symbol] = uint16_t(next);
                length[symbol] = uint8_t(bits);
                if (bits <= kFastBits)
                    std::fill_n(fast.begin() + (size_t(next) << (kFastBits - bits)), size_t(1) << (kFastBits - bits),
                                entry(symbol, bits));
            }
            maxCode[bits] = counts[bits - 1] ? (next << (16 - bits)) - 1 : -1;
            next <<= 1;
        }
        return defined = true;
    }

    // `window`: los próximos bits, alineados arriba. 0: código inválido.
    uint16_t find(uint64_t window) const {
        if (const uint16_t e = fast[window >> (64 - kFastBits)])
            return e;
        const int32_t top = int32_t(window >> 48);
        for (int bits = kFastBits + 1; bits <= 16; ++bits)
            if (top <= maxCode[bits])
                return entry(symbols[size_t((top >> (16 - bits)) + offset[bits]) & 255], bits);
        return 0;
    }
};

struct Layout {
    uint32_t width = 0, height = 0, components = 0;
    size_t sof = 0;
    uint32_t mcuHeight = 0, mcusPerRow = 0, mcuRows = 0;
    uint32_t blocks = 0;                          // por MCU
    std::array<uint8_t, kMaxBlocks> component{};  // de cada bloque de la MCU
    std::array<const HuffmanTable*, 4> dc{}, ac{};
    std::array<HuffmanTable, 8> tables;  // 4 DC y 4 AC
};

bool ParseHeader(std::span<const uint8_t> b, Layout& out) {
    std::array<uint8_t, 4> ids{}, h{}, v{};
    for (size_t pos = 2; pos + 4 <= b.size() && b[pos] == 0xFF;) {
        const uint8_t marker = b[pos + 1];
        if (marker == 0xFF) {  // relleno
            ++pos;
            continue;
        }
        const size_t length = (size_t(b[pos + 2]) << 8) | b[pos + 3];
        if (length < 2 || pos + 2 + length > b.size())
            return false;
        const auto s = b.subspan(pos + 4, length - 2);
        if (marker == 0xC0 || marker == 0xC1) {
            if (out.sof || s.size() < 6 || s[0] != 8 || s[5] < 1 || s[5] > 4 || s.size() < 6 + 3 * size_t(s[5]))
                return false;
            out.sof = pos;
            out.height = (uint32_t(s[1]) << 8) | s[2];
            out.width = (uint32_t(s[3]) << 8) | s[4];
            out.components = s[5];
            for (uint32_t c = 0; c < out.components; ++c) {
                ids[c] = s[6 + 3 * c];
                h[c] = s[7 + 3 * c] >> 4;
                v[c] = s[7 + 3 * c] & 15;
                if (h[c] < 1 || h[c] > 4 || v[c] < 1 || v[c] > 4)
                    return false;
            }
        } else if (marker == 0xC4) {
            for (size_t p = 0; p < s.size();) {
                if (p + 17 > s.size() || (s[p] & 0xEF) > 3)
                    return false;
                size_t total = 0;
                for (size_t i = 1; i <= 16; ++i)
                    total += s[p + i];
                const bool ac = s[p] >> 4;
                if (total > 256 || p + 17 + total > s.size() ||
                    !out.tables[(ac ? 4 : 0) + (s[p] & 3)].build(&s[p + 1], s.data() + p + 17, !ac))
                    return false;
                p += 17 + total;
            }
        } else if (marker == 0xDA) {
            if (!out.sof || !out.width || !out.height || s.size() < 1 + 2 * size_t(out.components) || s[0] != out.components)
                return false;
            const bool single = out.components == 1;  // su MCU es un bloque, sea cual sea su muestreo
            for (uint32_t c = 0; c < out.components; ++c) {
                const uint8_t select = s[2 + 2 * c];
                if (s[1 + 2 * c] != ids[c] || (select >> 4) > 3 || (select & 15) > 3)
                    return false;
                out.dc[c] = &out.tables[select >> 4];
                out.ac[c] = &out.tables[4 + (select & 15)];
                if (!out.dc[c]->defined || !out.ac[c]->defined)
                    return false;
                for (uint32_t i = 0; i < (single ? 1u : uint32_t(h[c]) * v[c]); ++i) {
                    if (out.blocks == kMaxBlocks)
                        return false;
                    out.component[out.blocks++] = uint8_t(c);
                }
            }
            const uint32_t mcuWidth = single ? 8 : 8 * *std::ranges::max_element(h);
            out.mcuHeight = single ? 8 : 8 * *std::ranges::max_element(v);
            out.mcusPerRow = (out.width + mcuWidth - 1) / mcuWidth;
            out.mcuRows = (out.height + out.mcuHeight - 1) / out.mcuHeight;
            return true;
        }
        pos += 2 + length;
    }
    return false;
}

// Ceros tras los datos: lo que un bloque puede leer de más antes de comprobar el final.
constexpr size_t kPadding = 64 * 31 / 8 + 16;

using Predictors = std::array<uint32_t, 4>;  // sin signo: leyendo desde un punto cualquiera pueden dar la vuelta

// Comienzo de una MCU: posición en bits (sin los ceros de relleno) y predicción DC con la que se llega a ella.
struct McuStart {
    uint64_t bit = 0;
    Predictors dc{};
};

// Pasa a la MCU siguiente sin guardar los coeficientes. false si hay un código imposible o se acaban los datos.
bool SkipMcu(const Layout& layout, const uint8_t* data, uint64_t end, McuStart& at) {
    McuStart next = at;
    for (uint32_t b = 0; b < layout.blocks; ++b) {
        if (next.bit >= end)
            return false;
        const uint32_t c = layout.component[b];
        uint64_t window = LoadBe64(data + (next.bit >> 3)) << (next.bit & 7);
        uint32_t e = layout.dc[c]->find(window);
        if (!e)
            return false;
        if (const uint32_t size = e >> 6) {
            const uint32_t value = uint32_t((window << ((e & 63) - size)) >> (64 - size));
            next.dc[c] += value < (1u << (size - 1)) ? value - (1u << size) + 1 : value;
        }
        next.bit += e & 63;
        const HuffmanTable& ac = *layout.ac[c];
        for (uint32_t k = 1; k < 64;) {
            window = LoadBe64(data + (next.bit >> 3)) << (next.bit & 7);
            e = ac.find(window);
            k += e >> 6;
            uint32_t bits = e & 63;
            if (k < 64 && e) {  // en cada lectura caben dos códigos
                e = ac.find(window << bits);
                k += e >> 6;
                bits += e & 63;
            }
            if (!e || (k > 64 && k < HuffmanTable::kEndOfBlock))
                return false;
            next.bit += bits;
        }
    }
    if (next.bit > end)
        return false;
    at = next;
    return true;
}

// Lo leído en un trozo: desde su punto de partida y, después, hasta enlazar con el siguiente.
struct Chunk {
    std::vector<McuStart> marks, tail;  // cada kCheckpointMcus MCU; `tail` sigue la cuenta de `marks`
    McuStart at;
    uint64_t count = 0;  // MCU leídas
    // Dónde enlaza con lo anterior: desde la marca `firstMark` las posiciones son las buenas. El número de MCU y la
    // predicción DC, relativos a su punto de partida, se corrigen con `base` y `dcBase`.
    size_t firstMark = 0;
    uint64_t linkCount = 0;  // MCU leídas por el anterior al enlazar
    Predictors linkDc{};
    int64_t base = 0;
    Predictors dcBase{};
};

class BitWriter {
public:
    explicit BitWriter(std::vector<uint8_t>& out) : out_(out) {}

    void put(uint32_t value, uint32_t count) {  // count <= 32
        bits_ = (bits_ << count) | (count < 32 ? value & ((1u << count) - 1) : value);
        for (used_ += count; used_ >= 8; used_ -= 8)
            byte(uint8_t(bits_ >> (used_ - 8)));
    }
    // Copia los bits [from, to) de `data`.
    void copy(const uint8_t* data, uint64_t from, uint64_t to) {
        if (const uint32_t align = uint32_t(std::min<uint64_t>((8 - used_) & 7, to - from))) {
            put(uint32_t((LoadBe64(data + (from >> 3)) << (from & 7)) >> (64 - align)), align);
            from += align;
        }
        const uint32_t shift = from & 7;
        const uint8_t* p = data + (from >> 3);
        for (; to - from >= 64; from += 64, p += 8) {
            const uint64_t v = (LoadBe64(p) << shift) | (shift ? p[8] >> (8 - shift) : 0);
            if ((~v - 0x0101010101010101) & v & 0x8080808080808080) {  // algún 0xFF: hay que intercalar ceros
                for (int i = 56; i >= 0; i -= 8)
                    byte(uint8_t(v >> i));
            } else {
                const uint64_t big = _byteswap_uint64(v);
                const auto* bytes = reinterpret_cast<const uint8_t*>(&big);
                out_.insert(out_.end(), bytes, bytes + 8);
            }
        }
        for (; from < to;) {
            const uint32_t n = uint32_t(std::min<uint64_t>(8, to - from));
            put(uint32_t((LoadBe64(data + (from >> 3)) << (from & 7)) >> (64 - n)), n);
            from += n;
        }
    }
    void finish() {
        if (used_)
            put(0xFF, 8 - used_);
    }

private:
    void byte(uint8_t v) {
        out_.push_back(v);
        if (v == 0xFF)
            out_.push_back(0);
    }

    std::vector<uint8_t>& out_;
    uint64_t bits_ = 0;
    uint32_t used_ = 0;
};

// Una franja empieza con la predicción DC a cero, no con la que tocaría. Se antepone una fila de MCU inventada, que
// no se muestra: bloques lisos cuyas diferencias DC suman esa predicción, con los códigos que haya en la tabla.
bool WritePrimer(const Layout& layout, const Predictors& target, BitWriter& writer) {
    Predictors at{};
    for (uint32_t mcu = 0; mcu < layout.mcusPerRow; ++mcu) {
        for (uint32_t b = 0; b < layout.blocks; ++b) {
            const uint32_t c = layout.component[b];
            const HuffmanTable &dc = *layout.dc[c], &ac = *layout.ac[c];
            const int32_t rest = int32_t(target[c] - at[c]);
            const uint32_t distance = uint32_t(std::abs(int64_t(rest)));
            uint32_t size = 0, value = 0;
            if (distance) {
                for (uint32_t s = 1; s <= 15; ++s)  // el mayor que no se pase
                    if (dc.length[s] && (1u << (s - 1)) <= distance)
                        size = s;
                value = std::min(distance, (1u << size) - 1);
                for (uint32_t s = 1; !size && s <= 15; ++s) {
                    if (dc.length[s]) {  // todos se pasan: de más ahora, y el siguiente bloque resta 2^(s-1)
                        size = s;
                        value = (1u << (s - 1)) + distance;
                    }
                }
                if (!size)
                    return false;
            }
            if (!dc.length[size] || !ac.length[0])
                return false;
            writer.put(dc.code[size], dc.length[size]);
            if (size) {
                writer.put(rest > 0 ? value : (1u << size) - 1 - value, size);
                at[c] += rest > 0 ? value : 0u - value;
            }
            writer.put(ac.code[0], ac.length[0]);
        }
    }
    return std::equal(at.begin(), at.begin() + layout.components, target.begin());
}

class Splitter {
public:
    Splitter(std::span<const uint8_t> header, std::span<const uint8_t> scan,
             const std::function<bool(const JpegStrip&)>& decode, const std::stop_token& stop)
        : header_(header), scan_(scan), decode_(decode), stop_(stop) {}

    SplitResult run() {
        if (scan_.size() < kMinScanBytes || !ParseHeader(header_, layout_))
            return SplitResult::Unsuitable;
        // Al menos 8 filas de MCU por franja: las que se decodifican de más no deben pesar.
        pieces_ = uint32_t(std::min<size_t>({AvailableProcessors(), scan_.size() / kMinPieceBytes, layout_.mcuRows / 8}));
        if (pieces_ < 2)
            return SplitResult::Unsuitable;
        rawEnd_ = scan_.size();
        chunks_.resize(pieces_);
        stuffed_.resize(pieces_ + 1);
        markers_.assign(pieces_, SIZE_MAX);
        bool done = false;
        try {
            done = each(&Splitter::countStuffing) && allocate() && each(&Splitter::removeStuffing) &&
                   each(&Splitter::read) && each(&Splitter::link) && resolve() && each(&Splitter::decodeStrip);
        } catch (const std::bad_alloc&) {  // la pasada única necesita mucha menos memoria
        }
        if (stop_.stop_requested())
            return SplitResult::Stopped;
        return done ? SplitResult::Done : SplitResult::Unsuitable;
    }

private:
    // Un paso, con todos los trozos a la vez; el siguiente empieza cuando ha terminado con todos.
    bool each(bool (Splitter::*step)(uint32_t)) {
        ParallelFor(pieces_, [&](uint32_t k) {
            if (!failed_ && (stop_.stop_requested() || !(this->*step)(k)))
                failed_ = true;
        });
        return !failed_;
    }

    size_t rawBound(uint32_t k) const { return size_t(uint64_t(scan_.size()) * k / pieces_); }
    uint64_t bitBound(uint32_t k) const { return uint64_t(size_) * k / pieces_ * 8; }
    uint64_t endBit() const { return uint64_t(size_) * 8; }

    // Llama a `found` con la posición de cada cero de relleno (el que sigue a un 0xFF) de [from, to).
    template <typename F>
    size_t eachStuffed(size_t from, size_t to, F&& found) const {
        const uint8_t* b = scan_.data();
        for (size_t i = from ? from - 1 : 0; i + 1 < to;) {
            const auto* ff = static_cast<const uint8_t*>(std::memchr(b + i, 0xFF, to - 1 - i));
            if (!ff)
                break;
            i = size_t(ff - b);
            if (ff[1] != 0)
                return i;  // un marcador
            found(i + 1);
            i += 2;
        }
        return SIZE_MAX;
    }

    bool countStuffing(uint32_t k) {
        size_t count = 0;
        markers_[k] = eachStuffed(rawBound(k), rawBound(k + 1), [&](size_t) { ++count; });
        stuffed_[k + 1] = count;
        return true;
    }

    bool allocate() {
        // El primer marcador tiene que ser el final de la imagen; si no, está truncada o tiene más barridos.
        const auto marker = std::ranges::find_if(markers_, [](size_t m) { return m != SIZE_MAX; });
        if (marker == markers_.end() || scan_[*marker + 1] != 0xD9)
            return false;
        rawEnd_ = *marker;
        std::fill(stuffed_.begin() + (marker - markers_.begin()) + 2, stuffed_.end(), size_t(0));
        for (uint32_t k = 0; k < pieces_; ++k)
            stuffed_[k + 1] += stuffed_[k];
        size_ = rawEnd_ - stuffed_[pieces_];
        if (size_ < kMinScanBytes / 2)
            return false;
        data_ = std::make_unique_for_overwrite<uint8_t[]>(size_ + kPadding);
        std::memset(data_.get() + size_, 0, kPadding);
        return true;
    }

    bool removeStuffing(uint32_t k) {
        size_t from = std::min(rawBound(k), rawEnd_);
        const size_t to = std::min(rawBound(k + 1), rawEnd_);
        uint8_t* out = data_.get() + (from - (from == rawEnd_ ? stuffed_[pieces_] : stuffed_[k]));
        eachStuffed(from, to, [&](size_t zero) {
            std::memcpy(out, scan_.data() + from, zero - from);
            out += zero - from;
            from = zero + 1;
        });
        std::memcpy(out, scan_.data() + from, to - from);
        return true;
    }

    // Lee desde un punto cualquiera como si ahí empezara una MCU. Si aparece un código imposible, vuelve a empezar un
    // bit más allá; si no, tarde o temprano cae en el comienzo de una de verdad.
    bool read(uint32_t k) {
        Chunk& chunk = chunks_[k];
        McuStart at{bitBound(k)};
        const uint64_t to = bitBound(k + 1), end = endBit();
        while (at.bit < to) {
            if (chunk.count % kCheckpointMcus == 0) {
                if (failed_ || stop_.stop_requested())
                    return false;
                chunk.marks.push_back(at);
            }
            if (SkipMcu(layout_, data_.get(), end, at)) {
                ++chunk.count;
                continue;
            }
            if (end - at.bit < 8)
                break;  // los bits de relleno del final
            if (k == 0)
                return false;  // empezaba bien: los datos están dañados
            at = {at.bit + 1};
            chunk.marks.clear();
            chunk.count = 0;
        }
        chunk.at = at;
        return true;
    }

    // Sigue por la parte del siguiente hasta un comienzo de MCU que él también haya apuntado.
    bool link(uint32_t k) {
        if (k + 1 == pieces_)
            return true;
        Chunk &chunk = chunks_[k], &next = chunks_[k + 1];
        auto mark = next.marks.begin();
        for (;;) {
            while (mark != next.marks.end() && mark->bit < chunk.at.bit)
                ++mark;
            if (mark == next.marks.end())
                return false;  // no han coincidido
            if (mark->bit == chunk.at.bit) {
                next.firstMark = size_t(mark - next.marks.begin());
                next.linkCount = chunk.count;
                next.linkDc = chunk.at.dc;
                return true;
            }
            if (chunk.count % kCheckpointMcus == 0)
                chunk.tail.push_back(chunk.at);
            if (!SkipMcu(layout_, data_.get(), endBit(), chunk.at))
                return false;
            ++chunk.count;
        }
    }

    bool resolve() {
        for (uint32_t k = 1; k < pieces_; ++k) {
            const Chunk& previous = chunks_[k - 1];
            Chunk& chunk = chunks_[k];
            chunk.base = previous.base + int64_t(chunk.linkCount) - int64_t(chunk.firstMark) * kCheckpointMcus;
            for (size_t c = 0; c < 4; ++c)
                chunk.dcBase[c] = previous.dcBase[c] + chunk.linkDc[c] - chunk.marks[chunk.firstMark].dc[c];
        }
        // La última MCU tiene que acabar justo donde acaban los datos.
        const auto last = locate(uint64_t(layout_.mcusPerRow) * layout_.mcuRows);
        return last && endBit() - last->bit < 8;
    }

    // Comienzo de la MCU número `mcu` de la imagen.
    std::optional<McuStart> locate(uint64_t mcu) const {
        uint32_t k = pieces_ - 1;
        while (k > 0 && chunks_[k].base + int64_t(chunks_[k].firstMark) * kCheckpointMcus > int64_t(mcu))
            --k;
        const Chunk& chunk = chunks_[k];
        const uint64_t index = uint64_t(int64_t(mcu) - chunk.base);
        const size_t mark = size_t(index / kCheckpointMcus);
        McuStart at;
        if (mark < chunk.marks.size())
            at = chunk.marks[mark];
        else if (mark - chunk.marks.size() < chunk.tail.size())
            at = chunk.tail[mark - chunk.marks.size()];
        else if (index == chunk.count)
            at = chunk.at;
        else
            return std::nullopt;
        if (index != chunk.count || at.bit != chunk.at.bit) {
            for (uint64_t i = index % kCheckpointMcus; i > 0; --i)
                if (!SkipMcu(layout_, data_.get(), endBit(), at))
                    return std::nullopt;
        }
        for (size_t c = 0; c < 4; ++c)
            at.dc[c] += chunk.dcBase[c];
        return at;
    }

    // La franja lleva una fila de MCU de más por arriba y otra por abajo: el suavizado del croma (fancy upsampling)
    // ve así los mismos vecinos y el resultado es idéntico al de una sola pasada.
    bool decodeStrip(uint32_t k) {
        const uint32_t rows = layout_.mcuRows;
        JpegStrip strip;
        strip.keepFirst = uint32_t(uint64_t(rows) * k / pieces_);
        strip.keepLast = uint32_t(uint64_t(rows) * (k + 1) / pieces_);
        const uint32_t first = k ? strip.keepFirst - 1 : 0, last = std::min(strip.keepLast + 1, rows);
        strip.firstRow = k ? first - 1 : 0;  // antes de la primera, la de arranque
        strip.height = std::min(last * layout_.mcuHeight, layout_.height) - first * layout_.mcuHeight +
                       (k ? layout_.mcuHeight : 0);
        const auto from = locate(uint64_t(first) * layout_.mcusPerRow), to = locate(uint64_t(last) * layout_.mcusPerRow);
        if (!from || !to || strip.height > 65535)
            return false;
        auto& jpeg = strip.jpeg;
        const size_t bytes = size_t((to->bit - from->bit) / 8);
        jpeg.reserve(header_.size() + bytes + bytes / 64 + size_t(layout_.mcusPerRow) * layout_.blocks * 4 + 64);
        jpeg.assign(header_.begin(), header_.end());
        jpeg[layout_.sof + 5] = uint8_t(strip.height >> 8);
        jpeg[layout_.sof + 6] = uint8_t(strip.height);
        BitWriter writer(jpeg);
        if (k && !WritePrimer(layout_, from->dc, writer))
            return false;
        writer.copy(data_.get(), from->bit, to->bit);
        writer.finish();
        jpeg.insert(jpeg.end(), {uint8_t(0xFF), uint8_t(0xD9)});
        return decode_(strip);
    }

    std::span<const uint8_t> header_, scan_;
    const std::function<bool(const JpegStrip&)>& decode_;
    const std::stop_token& stop_;
    Layout layout_;
    uint32_t pieces_ = 0;
    std::atomic<bool> failed_ = false;
    std::vector<size_t> markers_, stuffed_;  // por trozo; `stuffed_[k]`: ceros de relleno antes del trozo k
    size_t rawEnd_ = 0, size_ = 0;
    std::unique_ptr<uint8_t[]> data_;  // los datos sin los ceros de relleno
    std::vector<Chunk> chunks_;
};

}  // namespace

SplitResult SplitJpeg(std::span<const uint8_t> header, std::span<const uint8_t> scan,
                      const std::function<bool(const JpegStrip&)>& decode, const std::stop_token& stop) {
    return Splitter(header, scan, decode, stop).run();
}
