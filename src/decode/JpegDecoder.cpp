#include "decode/JpegDecoder.h"

#include "decode/ColorManager.h"
#include "decode/Exif.h"

#include <turbojpeg.h>

#include <algorithm>
#include <cmath>
#include <csetjmp>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <new>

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

// Sin objetos con destructor: longjmp no los destruiría. Un aviso (p. ej. archivo truncado) no es un error y
// deja una imagen parcial que vale la pena mostrar.
bool DecompressRows(std::span<const uint8_t> bytes, JSAMPARRAY rows, uint32_t width, uint32_t height,
                    uint32_t denominator, J_COLOR_SPACE space, const std::stop_token& stop) {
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
    while (cinfo.output_scanline < cinfo.output_height)
        jpeg_read_scanlines(&cinfo, rows + cinfo.output_scanline, cinfo.output_height - cinfo.output_scanline);
    jpeg_destroy_decompress(&cinfo);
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
                             bool cmyk, const std::stop_token& stop) {
    std::vector<JSAMPROW> rows(height);
    for (uint32_t y = 0; y < height; ++y)
        rows[y] = data + size_t(y) * pitch;
    return DecompressRows(bytes_, rows.data(), width, height, denominator, cmyk ? JCS_CMYK : JCS_EXT_BGRA, stop);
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

    const auto transform = ColorTransform::Create(icc_, ColorInput::Bgra8);
    if (!transform) {
        // Camino rápido: libjpeg escribe filas completas en orden y nunca lee el destino,
        // apto para write-combined. JCS_EXT_BGRA garantiza alfa = 0xFF ("premultiplicado").
        return decompress(target.data, target.pitch, width, height, denominator, false, stop);
    }
    std::vector<uint8_t> bgra(size_t(stride) * height);
    if (!decompress(bgra.data(), stride, width, height, denominator, false, stop))
        return false;
    transform->apply(bgra.data(), stride, target.data, target.pitch, width, height);
    return true;
}
