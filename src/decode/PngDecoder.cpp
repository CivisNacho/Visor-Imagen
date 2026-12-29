#include "decode/PngDecoder.h"

#include "decode/ColorManager.h"
#include "decode/Exif.h"
#include "decode/Parallel.h"

#include <spng.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <utility>
#if defined(_M_X64) || defined(_M_IX86)
#include <emmintrin.h>
#endif

namespace {

uint32_t ReadBe32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

void WriteBe32(std::vector<uint8_t>& out, uint32_t v) {
    out.insert(out.end(), {uint8_t(v >> 24), uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v)});
}

// Chunk con CRC a cero: el contexto se crea con SPNG_CRC_USE, que no lo comprueba.
void WriteChunk(std::vector<uint8_t>& out, const char* type, std::span<const uint8_t> data) {
    WriteBe32(out, uint32_t(data.size()));
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data.begin(), data.end());
    WriteBe32(out, 0);
}

// Tolerante con CRC incorrectos, como la mayoría de visores; límites para chunks maliciosos.
void Configure(spng_ctx* ctx) {
    spng_set_crc_action(ctx, SPNG_CRC_USE, SPNG_CRC_USE);
    spng_set_chunk_limits(ctx, size_t(64) << 20, size_t(256) << 20);
}

spng_ctx* NewContext(std::span<const uint8_t> bytes) {
    spng_ctx* ctx = spng_ctx_new(0);
    if (!ctx)
        throw std::bad_alloc();
    Configure(ctx);
    spng_set_png_buffer(ctx, bytes.data(), bytes.size());
    return ctx;
}

// RGBA8 → BGRA8 premultiplicado (con conversión de color si hay perfil), en memoria cacheable.
void ToPremultipliedBgra(const uint8_t* src, uint8_t* dst, uint32_t width, const ColorTransform* transform) {
    if (!transform)
        return RgbaToPremultipliedBgra(src, dst, width);
    transform->apply(src, width * 4, dst, width * 4, width, 1);
    PremultiplyBgra(dst, width);
}

// Suma cada bloque horizontal de D píxeles BGRA de la fila en `sums` (4 canales de 16 bits por bloque: como
// mucho 8 × 8 × 255 al sumar también las D filas). Los bloques completos van de 4 en 4 píxeles con SSE2; el
// incompleto del borde derecho, escalar.
template <uint32_t D>
void AccumulateBlocks(const uint8_t* p, uint16_t* sums, uint32_t width) {
    uint32_t x = 0;
#if defined(_M_X64) || defined(_M_IX86)
    const __m128i zero = _mm_setzero_si128();
    const auto load = [&](uint32_t px) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + size_t(px) * 4)); };
    const auto add = [&](uint16_t* sum, __m128i pair) {  // pair: dos píxeles de 16 bits; se suman y se acumulan
        pair = _mm_add_epi16(pair, _mm_srli_si128(pair, 8));
        _mm_storel_epi64(reinterpret_cast<__m128i*>(sum), _mm_add_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(sum)), pair));
    };
    if constexpr (D == 2) {
        for (; x + 4 <= width; x += 4, sums += 8) {
            const __m128i v = load(x);
            add(sums, _mm_unpacklo_epi8(v, zero));
            add(sums + 4, _mm_unpackhi_epi8(v, zero));
        }
    } else {
        for (; x + D <= width; x += D, sums += 4) {
            __m128i t = zero;
            for (uint32_t k = 0; k < D; k += 4) {
                const __m128i v = load(x + k);
                t = _mm_add_epi16(t, _mm_add_epi16(_mm_unpacklo_epi8(v, zero), _mm_unpackhi_epi8(v, zero)));
            }
            add(sums, t);
        }
    }
#endif
    for (uint32_t k = 0; x < width; ++x, ++k) {
        if (k == D) {
            k = 0;
            sums += 4;
        }
        const uint8_t* q = p + size_t(x) * 4;
        sums[0] = uint16_t(sums[0] + q[0]), sums[1] = uint16_t(sums[1] + q[1]);
        sums[2] = uint16_t(sums[2] + q[2]), sums[3] = uint16_t(sums[3] + q[3]);
    }
}

// Descomprime los IDAT en otro hilo mientras el que llama deshace los filtros y convierte el color: la descompresión,
// que es lo que más tarda, no se puede repartir. spng lee de aquí el mismo PNG, con los datos ya descomprimidos en
// bloques deflate sin comprimir, y sigue haciendo todo lo demás.
class InflatedPng {
public:
    // Vacío si no compensa (pequeño) o el archivo no es lo que se espera: spng lo lee entero, como siempre.
    static std::unique_ptr<InflatedPng> Create(std::span<const uint8_t> bytes, uint64_t rawSize) {
        if (rawSize > kMaxRawBytes || AvailableProcessors() < 2)
            return nullptr;
        std::unique_ptr<InflatedPng> png(new InflatedPng);
        size_t compressed = 0;
        for (size_t pos = 8; pos + 12 <= bytes.size();) {
            const size_t length = ReadBe32(&bytes[pos]);
            const bool idat = std::memcmp(&bytes[pos + 4], "IDAT", 4) == 0;
            if (idat && png->idat_.empty())
                png->pending_.assign(bytes.begin(), bytes.begin() + ptrdiff_t(pos));
            if (idat) {  // el último puede estar truncado: se usa lo que haya
                png->idat_.push_back(bytes.subspan(pos + 8, std::min(length, bytes.size() - pos - 8)));
                compressed += png->idat_.back().size();
            } else if (!png->idat_.empty()) {
                break;
            }
            if (length > bytes.size() - pos - 12)
                break;
            pos += length + 12;
        }
        if (compressed < kMinCompressedBytes)
            return nullptr;
        png->rawLeft_ = rawSize;
        const uint64_t blocks = (rawSize + kStoredBlock - 1) / kStoredBlock;
        WriteBe32(png->pending_, uint32_t(2 + rawSize + blocks * 5 + 4));
        for (const uint8_t v : {uint8_t('I'), uint8_t('D'), uint8_t('A'), uint8_t('T'), uint8_t(0x78), uint8_t(0x01)})
            png->pending_.push_back(v);
        png->ctx_.reset(spng_ctx_new(0));
        if (!png->ctx_)
            throw std::bad_alloc();
        Configure(png->ctx_.get());
        spng_set_png_stream(png->ctx_.get(), [](spng_ctx*, void* self, void* out, size_t length) {
            return static_cast<InflatedPng*>(self)->read(static_cast<uint8_t*>(out), length);
        }, png.get());
        png->thread_ = std::jthread([self = png.get()] { self->inflateAll(); });
        return png;
    }
    ~InflatedPng() {
        std::lock_guard lock(mutex_);
        closed_ = true;
        changed_.notify_all();
    }

    spng_ctx* context() const { return ctx_.get(); }

private:
    static constexpr size_t kMinCompressedBytes = 128 * 1024;
    static constexpr uint64_t kMaxRawBytes = 2'000'000'000;  // cabe en un solo IDAT
    static constexpr size_t kStoredBlock = 65535;
    static constexpr size_t kBufferBytes = 256 * 1024;

    struct Buffer {
        std::unique_ptr<uint8_t[]> data = std::make_unique_for_overwrite<uint8_t[]>(kBufferBytes);
        size_t size = 0;
    };

    InflatedPng() = default;

    // Hilo que descomprime. Ante un error entrega lo que haya salido, como un archivo truncado.
    void inflateAll() {
        z_stream stream{};
        if (inflateInit(&stream) == Z_OK) {
            size_t next = 0;
            int result = Z_OK;
            while (result == Z_OK) {
                Buffer* buffer = nullptr;
                {
                    std::unique_lock lock(mutex_);
                    changed_.wait(lock, [&] { return closed_ || written_ - consumed_ < buffers_.size(); });
                    if (closed_)
                        break;
                    buffer = &buffers_[written_ % buffers_.size()];
                }
                stream.next_out = buffer->data.get();
                stream.avail_out = uInt(kBufferBytes);
                while (result == Z_OK && stream.avail_out) {
                    if (!stream.avail_in) {
                        if (next == idat_.size())
                            break;
                        stream.next_in = const_cast<Bytef*>(idat_[next].data());
                        stream.avail_in = uInt(idat_[next++].size());
                        continue;
                    }
                    result = inflate(&stream, Z_NO_FLUSH);
                }
                buffer->size = kBufferBytes - stream.avail_out;
                if (stream.avail_out)
                    result = Z_STREAM_END;  // no hay más
                std::lock_guard lock(mutex_);
                ++written_;
                changed_.notify_all();
            }
            inflateEnd(&stream);
        }
        std::lock_guard lock(mutex_);
        finished_ = true;
        changed_.notify_all();
    }

    // Lo que pide spng: el comienzo del archivo y, después, los datos en bloques sin comprimir.
    int read(uint8_t* out, size_t length) {
        while (length) {
            size_t n = std::min(length, pending_.size() - pendingUsed_);
            if (n) {
                std::memcpy(out, pending_.data() + pendingUsed_, n);
                pendingUsed_ += n;
            } else if (!blockLeft_) {
                if (!rawLeft_) {  // suma de control y final del archivo
                    if (std::exchange(ended_, true))
                        return SPNG_IO_EOF;
                    pending_.clear();
                    pendingUsed_ = 0;
                    WriteBe32(pending_, adler_);
                    WriteBe32(pending_, 0);  // CRC del IDAT
                    WriteChunk(pending_, "IEND", {});
                    continue;
                }
                blockLeft_ = size_t(std::min<uint64_t>(rawLeft_, kStoredBlock));
                rawLeft_ -= blockLeft_;
                pending_ = {uint8_t(rawLeft_ == 0), uint8_t(blockLeft_), uint8_t(blockLeft_ >> 8), uint8_t(~blockLeft_),
                            uint8_t(~blockLeft_ >> 8)};
                pendingUsed_ = 0;
            } else {
                const Buffer* buffer = current();
                if (!buffer)
                    return SPNG_IO_EOF;
                n = std::min({length, blockLeft_, buffer->size - bufferUsed_});
                std::memcpy(out, buffer->data.get() + bufferUsed_, n);
                adler_ = uint32_t(adler32(adler_, out, uInt(n)));
                bufferUsed_ += n;
                blockLeft_ -= n;
            }
            out += n;
            length -= n;
        }
        return 0;
    }

    // El búfer que se está leyendo, con algo por leer; espera a que esté listo. nullptr si no hay más.
    const Buffer* current() {
        if (reading_ && bufferUsed_ < reading_->size)
            return reading_;
        std::unique_lock lock(mutex_);
        for (;;) {
            if (reading_) {  // terminado: se devuelve al que descomprime
                ++consumed_;
                reading_ = nullptr;
                changed_.notify_all();
            }
            changed_.wait(lock, [&] { return finished_ || consumed_ < written_; });
            if (consumed_ == written_)
                return nullptr;
            reading_ = &buffers_[consumed_ % buffers_.size()];
            bufferUsed_ = 0;
            if (reading_->size)
                return reading_;
        }
    }

    struct FreeContext {
        void operator()(spng_ctx* ctx) const { spng_ctx_free(ctx); }
    };
    std::vector<std::span<const uint8_t>> idat_;
    std::vector<uint8_t> pending_;  // cabeceras que faltan por entregar
    size_t pendingUsed_ = 0, blockLeft_ = 0, bufferUsed_ = 0;
    uint64_t rawLeft_ = 0;
    uint32_t adler_ = 1;
    bool ended_ = false;
    const Buffer* reading_ = nullptr;
    std::unique_ptr<spng_ctx, FreeContext> ctx_;

    std::array<Buffer, 4> buffers_;
    std::mutex mutex_;  // lo que sigue
    std::condition_variable changed_;
    uint64_t written_ = 0, consumed_ = 0;  // búferes
    bool finished_ = false, closed_ = false;
    std::jthread thread_;  // el último: se espera a que acabe antes de soltar lo demás
};

}  // namespace

PngDecoder::PngDecoder(std::span<const uint8_t> bytes) : bytes_(bytes), ctx_(NewContext(bytes)) {}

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

    spng_exif exif{};
    if (spng_get_exif(ctx_, &exif) == 0)
        info.orientation = ExifOrientationWithHeader({reinterpret_cast<const uint8_t*>(exif.data), exif.length});
    spng_iccp iccp{};
    if (spng_get_iccp(ctx_, &iccp) == 0)
        transform_ = ColorTransform::Create({reinterpret_cast<const uint8_t*>(iccp.profile), iccp.profile_len},
                                            ColorInput::Rgba8);

    canvasWidth_ = ihdr.width;
    canvasHeight_ = ihdr.height;
    parseAnimation();
    info.animated = frames_.size() > 1;
    info.hasAlpha = info.hasAlpha || info.animated;
    info.format = info.animated ? L"APNG" : L"PNG";
    return true;
}

// Separa los fotogramas APNG. Ante cualquier incoherencia se queda en imagen estática.
void PngDecoder::parseAnimation() {
    const auto b = bytes_;
    bool animated = false;
    bool seenIdat = false;
    Frame* current = nullptr;
    std::vector<Frame> frames;
    for (size_t pos = 8; pos + 12 <= b.size();) {
        const uint32_t length = ReadBe32(&b[pos]);
        if (length > b.size() - pos - 12)
            break;
        const auto type = b.subspan(pos + 4, 4);
        const auto data = b.subspan(pos + 8, length);
        const auto chunk = b.subspan(pos, size_t(length) + 12);
        const auto is = [&](const char* t) { return std::memcmp(type.data(), t, 4) == 0; };
        pos += size_t(length) + 12;

        if (is("IHDR") && length == 13) {
            ihdr_ = data;
        } else if ((is("PLTE") || is("tRNS")) && !seenIdat) {
            paletteChunks_.push_back(chunk);
        } else if (is("acTL") && length == 8 && !seenIdat) {
            animated = ReadBe32(&data[0]) > 1;
        } else if (is("fcTL") && length == 26 && animated) {
            Frame frame{};
            frame.width = ReadBe32(&data[4]);
            frame.height = ReadBe32(&data[8]);
            frame.x = ReadBe32(&data[12]);
            frame.y = ReadBe32(&data[16]);
            const uint32_t num = (uint32_t(data[20]) << 8) | data[21];
            const uint32_t den = (uint32_t(data[22]) << 8) | data[23];
            frame.delayMs = NormalizeFrameDelay(num * 1000 / (den ? den : 100));
            frame.dispose = data[24];
            frame.blend = data[25];
            if (frame.width == 0 || frame.height == 0 || frame.x > canvasWidth_ || frame.y > canvasHeight_ ||
                frame.width > canvasWidth_ - frame.x || frame.height > canvasHeight_ - frame.y || frame.dispose > 2 ||
                frame.blend > 1)
                return;
            frames.push_back(std::move(frame));
            current = &frames.back();
        } else if (is("IDAT")) {
            seenIdat = true;
            // La imagen por defecto forma parte de la animación solo si su fcTL va antes de IDAT.
            if (current && frames.size() == 1)
                current->data.push_back(data);
        } else if (is("fdAT") && current && length > 4) {
            current->data.push_back(data.subspan(4));
        } else if (is("IEND")) {
            break;
        }
    }
    std::erase_if(frames, [](const Frame& f) { return f.data.empty(); });
    if (animated && frames.size() > 1 && ihdr_.size() == 13)
        frames_ = std::move(frames);
}

bool PngDecoder::decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) {
    if (denominator < 1 || denominator > maxScaleDenominator())
        return false;
    spng_ihdr ihdr{};
    if (spng_get_ihdr(ctx_, &ihdr) != 0)
        return false;
    std::unique_ptr<InflatedPng> inflated;
    if (ihdr.interlace_method == SPNG_INTERLACE_NONE) {
        const uint32_t channels = ihdr.color_type == SPNG_COLOR_TYPE_TRUECOLOR         ? 3
                                  : ihdr.color_type == SPNG_COLOR_TYPE_TRUECOLOR_ALPHA ? 4
                                  : ihdr.color_type == SPNG_COLOR_TYPE_GRAYSCALE_ALPHA ? 2
                                                                                       : 1;
        inflated = InflatedPng::Create(bytes_, ((uint64_t(ihdr.width) * channels * ihdr.bit_depth + 7) / 8 + 1) * ihdr.height);
    }
    spng_ctx* const ctx = inflated ? inflated->context() : ctx_;
    if (spng_decode_image(ctx, nullptr, 0, SPNG_FMT_RGBA8, SPNG_DECODE_TRNS | SPNG_DECODE_PROGRESSIVE) != 0)
        return false;

    const size_t rowBytes = size_t(ihdr.width) * 4;
    // Entrelazado: cada pasada reescribe filas, así que se compone en RAM y se convierte al final.
    // Sin entrelazar: un buffer de fila, convertido y copiado de una vez a la textura.
    const bool interlaced = ihdr.interlace_method != SPNG_INTERLACE_NONE;
    std::vector<uint8_t> rows(interlaced ? rowBytes * ihdr.height : rowBytes);
    std::vector<uint8_t> bgra(rowBytes);
    // Reducida: cada fila de salida es el promedio (premultiplicado) de un bloque de denominator × denominator
    // píxeles; los bloques del borde derecho e inferior, incompletos, se promedian con los que tienen.
    const uint32_t d = denominator;
    const uint32_t outWidth = ScaledSize(ihdr.width, d), outHeight = ScaledSize(ihdr.height, d);
    std::vector<uint16_t> sums(d > 1 ? size_t(outWidth) * 4 : 0);
    std::vector<uint8_t> reduced(d > 1 ? size_t(outWidth) * 4 : 0);
    const auto emitReduced = [&](uint32_t outY, uint32_t rowsInBlock) {
        for (uint32_t x = 0; x < outWidth; ++x) {
            const uint32_t count = std::min(d, ihdr.width - x * d) * rowsInBlock;
            for (int c = 0; c < 4; ++c)
                reduced[size_t(x) * 4 + c] = uint8_t((sums[size_t(x) * 4 + c] + count / 2) / count);
        }
        std::memcpy(target.data + size_t(outY) * target.pitch, reduced.data(), reduced.size());
        std::fill(sums.begin(), sums.end(), uint16_t(0));
    };
    const auto store = [&](const uint8_t* rgba, uint32_t y) {
        ToPremultipliedBgra(rgba, bgra.data(), ihdr.width, transform_.get());
        if (d == 1) {
            std::memcpy(target.data + size_t(y) * target.pitch, bgra.data(), rowBytes);
            return;
        }
        switch (d) {
        case 2: AccumulateBlocks<2>(bgra.data(), sums.data(), ihdr.width); break;
        case 4: AccumulateBlocks<4>(bgra.data(), sums.data(), ihdr.width); break;
        default: AccumulateBlocks<8>(bgra.data(), sums.data(), ihdr.width); break;
        }
        if ((y + 1) % d == 0 || y + 1 == ihdr.height)
            emitReduced(y / d, y % d + 1);
    };

    uint32_t rowsDone = 0;
    int err = 0;
    do {
        if (stop.stop_requested())
            return false;
        spng_row_info rowInfo{};
        err = spng_get_row_info(ctx, &rowInfo);
        if (err != 0)
            break;
        uint8_t* row = interlaced ? rows.data() + size_t(rowInfo.row_num) * rowBytes : rows.data();
        err = spng_decode_row(ctx, row, rowBytes);
        if (!interlaced && (err == 0 || err == SPNG_EOI)) {
            store(row, rowInfo.row_num);
            ++rowsDone;
        }
    } while (err == 0);

    if (interlaced) {
        if (err != SPNG_EOI)
            return false;
        for (uint32_t y = 0; y < ihdr.height; ++y)
            store(rows.data() + size_t(y) * rowBytes, y);
        return true;
    }

    if (err == SPNG_EOI)
        return true;
    // Archivo truncado: se muestra lo decodificado y el resto queda transparente.
    if (rowsDone == 0)
        return false;
    if (d > 1 && rowsDone % d != 0)
        emitReduced(rowsDone / d, rowsDone % d);  // el bloque a medias, con las filas que llegaron
    for (uint32_t y = (rowsDone + d - 1) / d; y < outHeight; ++y)
        std::memset(target.data + size_t(y) * target.pitch, 0, size_t(outWidth) * 4);
    return true;
}

// Reconstruye un PNG con el contenido del fotograma y lo decodifica a BGRA premultiplicado.
bool PngDecoder::decodeFrame(const Frame& frame, std::vector<uint8_t>& bgra) const {
    std::vector<uint8_t> png = {137, 80, 78, 71, 13, 10, 26, 10};
    uint8_t ihdr[13];
    std::memcpy(ihdr, ihdr_.data(), 13);
    for (int i = 0; i < 4; ++i) {
        ihdr[i] = uint8_t(frame.width >> (24 - 8 * i));
        ihdr[4 + i] = uint8_t(frame.height >> (24 - 8 * i));
    }
    WriteChunk(png, "IHDR", ihdr);
    for (const auto& chunk : paletteChunks_)
        png.insert(png.end(), chunk.begin(), chunk.end());
    for (const auto& data : frame.data)
        WriteChunk(png, "IDAT", data);
    WriteChunk(png, "IEND", {});

    spng_ctx* ctx = NewContext(png);
    const auto freeContext = std::unique_ptr<spng_ctx, decltype(&spng_ctx_free)>(ctx, spng_ctx_free);
    std::vector<uint8_t> rgba(size_t(frame.width) * frame.height * 4);
    if (spng_decode_image(ctx, rgba.data(), rgba.size(), SPNG_FMT_RGBA8, SPNG_DECODE_TRNS) != 0)
        return false;
    bgra.resize(rgba.size());
    const size_t rowBytes = size_t(frame.width) * 4;
    for (uint32_t y = 0; y < frame.height; ++y)
        ToPremultipliedBgra(rgba.data() + y * rowBytes, bgra.data() + y * rowBytes, frame.width, transform_.get());
    return true;
}

FrameResult PngDecoder::decodeNextFrame(const DecodeTarget& target, uint32_t& delayMs, const std::stop_token& stop) {
    if (nextFrame_ >= frames_.size())
        return FrameResult::End;
    if (stop.stop_requested())
        return FrameResult::Error;
    const size_t canvasRow = size_t(canvasWidth_) * 4;
    if (canvas_.empty())
        canvas_.assign(canvasRow * canvasHeight_, 0);

    // Dispose del fotograma anterior antes de dibujar el actual.
    if (nextFrame_ > 0) {
        const Frame& prev = frames_[nextFrame_ - 1];
        for (uint32_t y = 0; y < prev.height; ++y) {
            uint8_t* row = canvas_.data() + (prev.y + y) * canvasRow + size_t(prev.x) * 4;
            if (prev.dispose == 1 || (prev.dispose == 2 && previous_.empty()))
                std::memset(row, 0, size_t(prev.width) * 4);
            else if (prev.dispose == 2)
                std::memcpy(row, previous_.data() + (prev.y + y) * canvasRow + size_t(prev.x) * 4, size_t(prev.width) * 4);
        }
    }

    const Frame& frame = frames_[nextFrame_++];
    if (frame.dispose == 2)
        previous_ = canvas_;
    std::vector<uint8_t> pixels;
    if (!decodeFrame(frame, pixels))
        return nextFrame_ == 1 ? FrameResult::Error : FrameResult::End;

    for (uint32_t y = 0; y < frame.height; ++y) {
        const uint8_t* src = pixels.data() + size_t(y) * frame.width * 4;
        uint8_t* dst = canvas_.data() + (frame.y + y) * canvasRow + size_t(frame.x) * 4;
        if (frame.blend == 0) {
            std::memcpy(dst, src, size_t(frame.width) * 4);
            continue;
        }
        for (uint32_t x = 0; x < frame.width * 4; x += 4) {  // OVER en premultiplicado
            const uint32_t inverse = 255 - src[x + 3];
            for (int c = 0; c < 4; ++c)
                dst[x + c] = uint8_t(src[x + c] + (dst[x + c] * inverse + 127) / 255);
        }
    }
    for (uint32_t y = 0; y < canvasHeight_; ++y)
        std::memcpy(target.data + size_t(y) * target.pitch, canvas_.data() + y * canvasRow, canvasRow);
    delayMs = frame.delayMs;
    return FrameResult::Frame;
}
