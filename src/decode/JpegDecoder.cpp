#include "decode/JpegDecoder.h"

#include "decode/ColorManager.h"
#include "decode/Exif.h"
#include "decode/JpegSplit.h"
#include "decode/Parallel.h"

#include <turbojpeg.h>

#include <algorithm>
#include <cmath>
#include <csetjmp>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <new>
#include <numeric>
#include <optional>

#include <jpeglib.h>

namespace {

// libjpeg informa de los errores con longjmp. El monitor de progreso, al que también llama mientras lee los
// barridos de un JPEG progresivo, sale igual en cuanto se cancela: TurboJPEG no se puede interrumpir.
struct JpegContext {
    jpeg_error_mgr error;  // primero: libjpeg solo nos devuelve este puntero
    jpeg_progress_mgr progress;
    const std::stop_token* stop;
    jmp_buf* jump;
};

// Filas que libjpeg entrega de una vez (como mucho rec_outbuf_height, 1-4) y que se convierten con el perfil ICC.
constexpr uint32_t kStagedRows = 4;

// Sin objetos con destructor: longjmp no los destruiría. Un aviso (p. ej. archivo truncado) no es un error y
// deja una imagen parcial que vale la pena mostrar. Con `transform`, cada tanda de filas pasa por `staging`
// (kStagedRows filas BGRA) y se convierte al salir de libjpeg, aún en caché, sin un búfer de la imagen entera.
bool DecompressRows(std::span<const uint8_t> bytes, JSAMPARRAY rows, uint32_t width, uint32_t height,
                    uint32_t denominator, J_COLOR_SPACE space, const std::stop_token& stop,
                    const ColorTransform* transform = nullptr, uint8_t* staging = nullptr) {
    jpeg_decompress_struct cinfo;
    jmp_buf jump;
    JpegContext context;
    context.stop = &stop;
    context.jump = &jump;
    cinfo.err = jpeg_std_error(&context.error);
    context.error.error_exit = [](j_common_ptr c) { longjmp(*reinterpret_cast<JpegContext*>(c->err)->jump, 1); };
    context.error.output_message = [](j_common_ptr) {};
    context.progress.progress_monitor = [](j_common_ptr c) {
        auto* context = reinterpret_cast<JpegContext*>(c->err);
        if (context->stop->stop_requested())
            longjmp(*context->jump, 1);
    };
#pragma warning(suppress : 4611)  // aquí no hay objetos con destructor
    if (setjmp(jump)) {
        jpeg_destroy_decompress(&cinfo);
        return false;
    }
    jpeg_create_decompress(&cinfo);
    cinfo.progress = &context.progress;
    jpeg_mem_src(&cinfo, bytes.data(), static_cast<unsigned long>(bytes.size()));
    jpeg_read_header(&cinfo, TRUE);
    cinfo.out_color_space = space;
    cinfo.scale_num = 1;
    cinfo.scale_denom = denominator;
    jpeg_start_decompress(&cinfo);
    if (cinfo.output_width != width || cinfo.output_height != height)
        context.error.error_exit(reinterpret_cast<j_common_ptr>(&cinfo));
    const uint32_t stride = width * 4;
    JSAMPROW staged[kStagedRows];
    for (uint32_t i = 0; i < kStagedRows; ++i)
        staged[i] = staging + size_t(i) * stride;
    while (cinfo.output_scanline < cinfo.output_height) {
        const JDIMENSION y = cinfo.output_scanline;
        if (!transform) {
            jpeg_read_scanlines(&cinfo, rows + y, cinfo.output_height - y);
            continue;
        }
        const JDIMENSION n = jpeg_read_scanlines(&cinfo, staged, std::min<JDIMENSION>(kStagedRows, cinfo.output_height - y));
        // Se convierte en el búfer (en caché) y la fila sale de una vez: el destino es write-combined.
        for (JDIMENSION i = 0; i < n; ++i) {
            transform->apply(staged[i], stride, staged[i], stride, width, 1);
            std::memcpy(rows[y + i], staged[i], stride);
        }
    }
    jpeg_destroy_decompress(&cinfo);
    return true;
}

// Por debajo de esto (píxeles de salida) arrancar hilos y repetir cabeceras no compensa.
#ifdef VISOR_FUZZ
constexpr uint64_t kStripsFromPixels = 1'000;  // el fuzzer llega a esta vía con archivos pequeños
#else
constexpr uint64_t kStripsFromPixels = 1'000'000;
#endif

// JPEG secuencial con marcadores de reinicio: cada intervalo empieza con la predicción DC a cero, así que una
// franja de filas de MCU que empiece en uno se decodifica como un JPEG aparte (la cabecera con otra altura y
// sus intervalos renumerados), cada una en un hilo. La franja arranca un periodo de reinicio antes y acaba
// una fila de MCU después, y esas filas se descartan: el suavizado del croma (fancy upsampling) ve así los
// mismos vecinos y el resultado es idéntico al de una sola pasada.
// Sin marcadores de reinicio, las franjas las prepara SplitJpeg.
// nullopt si el archivo no se presta (progresivo, truncado, pequeño…): decide la pasada única.
std::optional<bool> DecompressStrips(std::span<const uint8_t> b, JSAMPARRAY rows, uint32_t width, uint32_t height,
                                     uint32_t denominator, J_COLOR_SPACE space, const std::stop_token& stop,
                                     const ColorTransform* transform) {
    size_t pos = 2, sof = 0, headerEnd = 0;
    uint32_t restart = 0, components = 0, jpegW = 0, jpegH = 0, hMax = 1, vMax = 1;
    while (pos + 4 <= b.size() && b[pos] == 0xFF) {
        const uint8_t marker = b[pos + 1];
        if (marker == 0xFF) {  // relleno
            ++pos;
            continue;
        }
        const size_t length = (size_t(b[pos + 2]) << 8) | b[pos + 3];
        if (length < 2 || pos + 2 + length > b.size())
            return std::nullopt;
        const uint8_t* s = b.data() + pos + 4;
        if (marker == 0xC0 || marker == 0xC1) {  // SOF secuencial con Huffman
            components = length >= 8 ? s[5] : 0;
            if (!components || length < 8 + 3 * size_t(components))
                return std::nullopt;
            sof = pos;
            jpegH = (uint32_t(s[1]) << 8) | s[2];
            jpegW = (uint32_t(s[3]) << 8) | s[4];
            for (uint32_t c = 0; c < components; ++c) {
                hMax = std::max<uint32_t>(hMax, s[7 + 3 * c] >> 4);
                vMax = std::max<uint32_t>(vMax, s[7 + 3 * c] & 15);
            }
        } else if (marker >= 0xC2 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC) {
            return std::nullopt;  // progresivo, sin pérdida o aritmético
        } else if (marker == 0xDD && length >= 4) {
            restart = (uint32_t(s[0]) << 8) | s[1];
        } else if (marker == 0xDA) {
            if (!sof || s[0] != components)  // un único barrido con todos los componentes
                return std::nullopt;
            headerEnd = pos + 2 + length;
            break;
        }
        pos += 2 + length;
    }
    if (!headerEnd || !jpegW || !jpegH || hMax > 4 || vMax > 4)
        return std::nullopt;

    // Un barrido de un solo componente tiene MCU de un bloque, sea cual sea su muestreo.
    const uint32_t mcuW = components == 1 ? 8 : 8 * hMax, mcuH = components == 1 ? 8 : 8 * vMax;
    const size_t stagingBytes = transform ? size_t(width) * 4 * kStagedRows : 0;
    if (!restart) {
        const auto result = SplitJpeg(b.first(headerEnd), b.subspan(headerEnd), [&](const JpegStrip& strip) {
            const uint32_t rowsPerMcu = mcuH / denominator;
            const uint32_t keepLast = std::min(strip.keepLast * rowsPerMcu, height);
            std::vector<uint8_t> scratch(size_t(width) * 4), staging(stagingBytes);
            std::vector<JSAMPROW> stripRows((strip.height + denominator - 1) / denominator);
            for (uint32_t j = 0; j < stripRows.size(); ++j) {
                const uint32_t y = strip.firstRow * rowsPerMcu + j;
                stripRows[j] = y >= strip.keepFirst * rowsPerMcu && y < keepLast ? rows[y] : scratch.data();
            }
            return DecompressRows(strip.jpeg, stripRows.data(), width, uint32_t(stripRows.size()), denominator, space, stop,
                                  transform, staging.data());
        }, stop);
        if (result == SplitResult::Unsuitable)
            return std::nullopt;
        return result == SplitResult::Done;
    }
    if (uint64_t(width) * height < kStripsFromPixels)
        return std::nullopt;
    const uint32_t mcusPerRow = (jpegW + mcuW - 1) / mcuW, mcuRows = (jpegH + mcuH - 1) / mcuH;
    // Inicio de cada intervalo (tras SOS o tras su RST). Un archivo truncado o con barridos extra se deja a
    // la pasada única, que sabe mostrar lo que haya.
    std::vector<size_t> starts{headerEnd}, ends;
    for (size_t i = headerEnd;;) {
        const auto* ff = static_cast<const uint8_t*>(std::memchr(b.data() + i, 0xFF, b.size() - i));
        if (!ff || ff + 1 >= b.data() + b.size())
            return std::nullopt;
        i = size_t(ff - b.data());
        const uint8_t marker = ff[1];
        if (marker == 0x00 || marker == 0xFF) {  // byte escapado o relleno
            i += marker == 0x00 ? 2 : 1;
            continue;
        }
        ends.push_back(i);
        if (marker < 0xD0 || marker > 0xD7) {
            if (marker != 0xD9)
                return std::nullopt;
            break;
        }
        starts.push_back(i + 2);
        i += 2;
    }
    if (starts.size() != (uint64_t(mcusPerRow) * mcuRows + restart - 1) / restart)
        return std::nullopt;

    // Las franjas empiezan en filas de MCU donde también empieza un intervalo: múltiplos de `period`.
    const uint32_t period = restart / std::gcd(restart, mcusPerRow);
    // Al menos 4 periodos por franja: las filas que se decodifican de más no deben pesar.
    const uint32_t count = std::min(AvailableProcessors(), mcuRows / (4 * period));
    if (count < 2)
        return std::nullopt;
    std::vector<uint32_t> bounds{0};
    for (uint32_t k = 1; k < count; ++k)
        bounds.push_back(uint32_t(std::lround(double(k) * mcuRows / count / period)) * period);
    bounds.push_back(mcuRows);

    const auto decodeStrip = [&](uint32_t k) -> bool {
        try {
            const uint32_t first = k ? bounds[k] - period : 0;
            const uint32_t last = std::min(bounds[k + 1] + 1, mcuRows);
            const uint32_t subH = std::min(last * mcuH, jpegH) - first * mcuH;
            const size_t firstSegment = size_t(uint64_t(first) * mcusPerRow / restart);
            const size_t lastSegment = size_t((uint64_t(last) * mcusPerRow - 1) / restart);
            std::vector<uint8_t> jpeg(b.begin(), b.begin() + ptrdiff_t(headerEnd));
            jpeg.reserve(headerEnd + ends[lastSegment] - starts[firstSegment] + 2 * (lastSegment - firstSegment) + 2);
            jpeg[sof + 5] = uint8_t(subH >> 8);
            jpeg[sof + 6] = uint8_t(subH);
            for (size_t s = firstSegment; s <= lastSegment; ++s) {
                jpeg.insert(jpeg.end(), b.begin() + ptrdiff_t(starts[s]), b.begin() + ptrdiff_t(ends[s]));
                if (s < lastSegment)
                    jpeg.insert(jpeg.end(), {uint8_t(0xFF), uint8_t(0xD0 + (s - firstSegment) % 8)});
            }
            jpeg.insert(jpeg.end(), {uint8_t(0xFF), uint8_t(0xD9)});

            // Filas de salida de la franja; las de contexto van a una fila de descarte.
            const uint32_t outFirst = first * mcuH / denominator;
            const uint32_t outCount = (subH + denominator - 1) / denominator;
            const uint32_t keepFirst = bounds[k] * mcuH / denominator;
            const uint32_t keepLast = k + 1 == count ? height : bounds[k + 1] * mcuH / denominator;
            std::vector<uint8_t> scratch(size_t(width) * 4), staging(stagingBytes);
            std::vector<JSAMPROW> stripRows(outCount);
            for (uint32_t j = 0; j < outCount; ++j) {
                const uint32_t y = outFirst + j;
                stripRows[j] = y >= keepFirst && y < keepLast ? rows[y] : scratch.data();
            }
            return DecompressRows(jpeg, stripRows.data(), width, outCount, denominator, space, stop, transform,
                                  staging.data());
        } catch (...) {
            return false;
        }
    };
    std::vector<char> ok(count);
    ParallelFor(count, [&](uint32_t k) { ok[k] = decodeStrip(k); });
    if (stop.stop_requested())
        return false;
    if (!std::ranges::all_of(ok, [](char c) { return c != 0; }))
        return std::nullopt;  // datos dañados en alguna franja: la pasada única muestra lo que pueda
    return true;
}

}  // namespace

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

bool JpegDecoder::embeddedPreview(uint32_t& width, uint32_t& height) {
    if (cmyk_)
        return false;
    const uint32_t fullWidth = uint32_t(tj3Get(handle_, TJPARAM_JPEGWIDTH));
    const uint32_t fullHeight = uint32_t(tj3Get(handle_, TJPARAM_JPEGHEIGHT));
    // La mayor de las vistas previas MPF que sea una reducción del mismo encuadre: algunas cámaras guardan
    // previas con bandas negras (otra proporción). Las demás imágenes (la segunda vista de un estéreo, el
    // gain map en grises de los JPEG HDR de iPhone y Android, del mismo encuadre) no sirven.
    tjhandle probe = tj3Init(TJINIT_DECOMPRESS);
    if (!probe)
        return false;
    const bool grayFull = tj3Get(handle_, TJPARAM_COLORSPACE) == TJCS_GRAY;
    for (const auto& [image, type] : MpfImages(bytes_)) {
        if ((type != kMpfLargeThumbnailVga && type != kMpfLargeThumbnailFullHd) ||
            tj3DecompressHeader(probe, image.data(), image.size()) != 0)
            continue;
        const int colorspace = tj3Get(probe, TJPARAM_COLORSPACE);
        const uint32_t w = uint32_t(std::max(0, tj3Get(probe, TJPARAM_JPEGWIDTH)));
        const uint32_t h = uint32_t(std::max(0, tj3Get(probe, TJPARAM_JPEGHEIGHT)));
        const bool sameShape = w > 0 && h > 0 && std::abs(double(w) / h - double(fullWidth) / fullHeight) < 0.01 * double(fullWidth) / fullHeight;
        if (colorspace == TJCS_CMYK || colorspace == TJCS_YCCK || (colorspace == TJCS_GRAY && !grayFull) || !sameShape || w * 2 > fullWidth ||
            uint64_t(w) * h <= uint64_t(previewWidth_) * previewHeight_)
            continue;
        preview_ = image;
        previewWidth_ = w;
        previewHeight_ = h;
    }
    tj3Destroy(probe);
    width = previewWidth_;
    height = previewHeight_;
    return !preview_.empty();
}

bool JpegDecoder::decodeEmbeddedPreview(const DecodeTarget& target, const std::stop_token& stop) {
    if (preview_.empty() || stop.stop_requested())
        return false;
    // Otro handle: el principal conserva la cabecera de la imagen completa.
    tjhandle handle = tj3Init(TJINIT_DECOMPRESS);
    if (!handle)
        return false;
    const auto release = std::unique_ptr<void, decltype(&tj3Destroy)>(handle, tj3Destroy);
    if (tj3DecompressHeader(handle, preview_.data(), preview_.size()) != 0 ||
        uint32_t(tj3Get(handle, TJPARAM_JPEGWIDTH)) != previewWidth_ ||
        uint32_t(tj3Get(handle, TJPARAM_JPEGHEIGHT)) != previewHeight_)
        return false;
    // El color de la principal (la previa rara vez lleva perfil propio y comparte espacio con ella).
    const auto transform = ColorTransform::Create(icc_, ColorInput::Bgra8);
    const uint32_t stride = previewWidth_ * 4;
    const auto decompress = [&](uint8_t* data, uint32_t pitch) {
        return tj3Decompress8(handle, preview_.data(), preview_.size(), data, int(pitch), TJPF_BGRA) == 0 ||
               tj3GetErrorCode(handle) == TJERR_WARNING;
    };
    if (!transform)
        return decompress(target.data, target.pitch);
    std::vector<uint8_t> bgra(size_t(stride) * previewHeight_);
    if (!decompress(bgra.data(), stride))
        return false;
    transform->apply(bgra.data(), stride, target.data, target.pitch, previewWidth_, previewHeight_);
    return true;
}

bool JpegDecoder::decompress(uint8_t* data, uint32_t pitch, uint32_t width, uint32_t height, uint32_t denominator,
                             bool cmyk, const std::stop_token& stop, const ColorTransform* transform) {
    std::vector<JSAMPROW> rows(height);
    for (uint32_t y = 0; y < height; ++y)
        rows[y] = data + size_t(y) * pitch;
    const J_COLOR_SPACE space = cmyk ? JCS_CMYK : JCS_EXT_BGRA;
    if (const auto strips = DecompressStrips(bytes_, rows.data(), width, height, denominator, space, stop, transform))
        return *strips;
    std::vector<uint8_t> staging(transform ? size_t(width) * 4 * kStagedRows : 0);
    return DecompressRows(bytes_, rows.data(), width, height, denominator, space, stop, transform, staging.data());
}

// Sin vía YUV: se midió (Fase 4) que la conversión SIMD de TurboJPEG es tan barata que decodificar
// a planos no gana tiempo, y la subida YUV añade ~10 ms en la primera imagen. La GPU solo convierte AVIF.
bool JpegDecoder::decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) {
    if (stop.stop_requested())
        return false;
    const uint32_t width = ScaledSize(uint32_t(tj3Get(handle_, TJPARAM_JPEGWIDTH)), denominator);
    const uint32_t height = ScaledSize(uint32_t(tj3Get(handle_, TJPARAM_JPEGHEIGHT)), denominator);
    const uint32_t stride = width * 4;

    if (cmyk_) {
        std::vector<uint8_t> cmyk(size_t(stride) * height);
        if (!decompress(cmyk.data(), stride, width, height, denominator, true, stop))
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

    // libjpeg escribe filas completas en orden y nunca lee el destino, apto para write-combined.
    // JCS_EXT_BGRA garantiza alfa = 0xFF ("premultiplicado"); con perfil ICC lcms copia ese alfa.
    const auto transform = ColorTransform::Create(icc_, ColorInput::Bgra8);
    return decompress(target.data, target.pitch, width, height, denominator, false, stop, transform.get());
}
