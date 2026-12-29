#include "decode/TiffDecoder.h"

#include "decode/ColorManager.h"
#include "decode/Parallel.h"

#include <tiffio.h>

#include <algorithm>
#include <memory>

namespace {

TiffDecoder* Self(thandle_t handle) {
    return static_cast<TiffDecoder*>(handle);
}

// E/S sobre el archivo proyectado: libtiff no abre rutas (el proceso aislado no tiene acceso a ellas).
tmsize_t Read(thandle_t handle, void* buffer, tmsize_t size) {
    TiffDecoder* d = Self(handle);
    if (size <= 0 || d->position_ >= d->bytes_.size())
        return 0;
    const size_t n = size_t(std::min<uint64_t>(uint64_t(size), d->bytes_.size() - d->position_));
    std::memcpy(buffer, d->bytes_.data() + d->position_, n);
    d->position_ += n;
    return tmsize_t(n);
}

tmsize_t Write(thandle_t, void*, tmsize_t) {
    return 0;
}

toff_t Seek(thandle_t handle, toff_t offset, int whence) {
    TiffDecoder* d = Self(handle);
    const uint64_t base = whence == SEEK_CUR ? d->position_ : whence == SEEK_END ? d->bytes_.size() : 0;
    d->position_ = base + offset;
    return d->position_;
}

int Close(thandle_t) {
    return 0;
}

toff_t Size(thandle_t handle) {
    return Self(handle)->bytes_.size();
}

int Map(thandle_t handle, void** base, toff_t* size) {
    *base = const_cast<uint8_t*>(Self(handle)->bytes_.data());
    *size = Self(handle)->bytes_.size();
    return 1;
}

void Unmap(thandle_t, void*, toff_t) {}

// Sin salida por stderr: un archivo dañado es un error normal, que se ve en el visor.
int Quiet(TIFF*, void*, const char*, const char*, va_list) {
    return 1;
}

}  // namespace

TiffDecoder::~TiffDecoder() {
    if (tif_)
        TIFFClose(tif_);
}

bool TiffDecoder::readInfo(ImageInfo& info) {
    TIFFOpenOptions* options = TIFFOpenOptionsAlloc();
    if (!options)
        return false;
    TIFFOpenOptionsSetErrorHandlerExtR(options, Quiet, nullptr);
    TIFFOpenOptionsSetWarningHandlerExtR(options, Quiet, nullptr);
    tif_ = TIFFClientOpenExt("visor", "r", this, Read, Write, Seek, Close, Size, Map, Unmap, options);
    TIFFOpenOptionsFree(options);
    if (!tif_)
        return false;
    char message[1024];
    if (!TIFFRGBAImageOK(tif_, message))
        return false;
    uint32_t width = 0, height = 0;
    TIFFGetField(tif_, TIFFTAG_IMAGEWIDTH, &width);
    TIFFGetField(tif_, TIFFTAG_IMAGELENGTH, &height);
    if (width == 0 || height == 0)
        return false;
    width_ = width;
    height_ = height;
    TIFFGetFieldDefaulted(tif_, TIFFTAG_ORIENTATION, &orientation_);
    if (orientation_ < 1 || orientation_ > 8)
        orientation_ = 1;
    uint16_t extra = 0;
    uint16_t* types = nullptr;
    alpha_ = TIFFGetField(tif_, TIFFTAG_EXTRASAMPLES, &extra, &types) && extra > 0 &&
             (types[0] == EXTRASAMPLE_ASSOCALPHA || types[0] == EXTRASAMPLE_UNASSALPHA);
    uint32_t iccSize = 0;
    const uint8_t* icc = nullptr;
    if (TIFFGetField(tif_, TIFFTAG_ICCPROFILE, &iccSize, &icc) && icc && iccSize)
        icc_.assign(icc, icc + iccSize);

    info.width = width_;
    info.height = height_;
    info.hasAlpha = alpha_;
    info.orientation = uint8_t(orientation_);
    info.format = L"TIFF";
    return true;
}

bool TiffDecoder::decode(const DecodeTarget& target, uint32_t /*denominator*/, const std::stop_token& stop) {
    if (!tif_)
        return false;
    const auto transform = alpha_ ? nullptr : ColorTransform::Create(icc_, ColorInput::Bgra8);
    // Por bandas, para no duplicar en RAM las imágenes gigantes.
    uint32_t bandRows = uint32_t(std::clamp<uint64_t>((16ull << 20) / (uint64_t(width_) * 4), 1, height_));
    // Las tiras (o filas de teselas) se comprimen por separado: cada hilo decodifica bandas de tiras enteras.
    uint32_t unit = 0;
    if (!TIFFGetField(tif_, TIFFIsTiled(tif_) ? TIFFTAG_TILELENGTH : TIFFTAG_ROWSPERSTRIP, &unit) || unit == 0)
        unit = height_;
    uint32_t threads = 1;
    if (unit <= bandRows) {
        constexpr uint64_t kBandPixels = 512 * 1024;
        const uint32_t rows = uint32_t(std::min<uint64_t>(bandRows, kBandPixels / width_ + 1));
        bandRows = std::max(rows / unit, 1u) * unit;
        threads = std::min((height_ - 1) / bandRows + 1, AvailableProcessors());
    }
    std::atomic<uint32_t> next = 0;
    std::atomic<bool> failed = false;
    ParallelFor(threads, [&](uint32_t k) {
        if (failed || uint64_t(next) * bandRows >= height_)
            return;
        if (k == 0) {
            if (!decodeBands(target, transform.get(), bandRows, next, failed, stop))
                failed = true;
            return;
        }
        TiffDecoder decoder(bytes_);  // libtiff no admite varios hilos con el mismo TIFF abierto
        ImageInfo info;
        if (!decoder.readInfo(info) || !decoder.decodeBands(target, transform.get(), bandRows, next, failed, stop))
            failed = true;
    });
    return !failed;
}

// Decodifica las bandas que queden por hacer. false si alguna falla o se cancela.
bool TiffDecoder::decodeBands(const DecodeTarget& target, const ColorTransform* transform, uint32_t bandRows,
                              std::atomic<uint32_t>& next, const std::atomic<bool>& failed, const std::stop_token& stop) {
    char message[1024];
    TIFFRGBAImage image{};
    if (!TIFFRGBAImageBegin(&image, tif_, 0, message))
        return false;
    const auto end = std::unique_ptr<TIFFRGBAImage, decltype(&TIFFRGBAImageEnd)>(&image, TIFFRGBAImageEnd);
    // Píxeles en el orden almacenado: la orientación la aplica la vista, como el EXIF. Salida RGBA premultiplicada.
    image.req_orientation = image.orientation;
    std::vector<uint32_t> band(size_t(width_) * std::min(bandRows, height_));
    for (uint64_t y; (y = uint64_t(next++) * bandRows) < height_;) {
        if (failed || stop.stop_requested())
            return false;
        const uint32_t rows = uint32_t(std::min<uint64_t>(bandRows, height_ - y));
        image.row_offset = int(y);
        image.col_offset = 0;
        if (!TIFFRGBAImageGet(&image, band.data(), width_, rows))
            return false;
        for (uint32_t& p : band)  // RGBA → BGRA
            p = (p & 0xFF00FF00u) | ((p & 0xFFu) << 16) | ((p >> 16) & 0xFFu);
        const auto* src = reinterpret_cast<const uint8_t*>(band.data());
        const uint32_t stride = width_ * 4;
        for (uint32_t r = 0; r < rows; ++r, src += stride) {
            uint8_t* out = target.data + size_t(y + r) * target.pitch;
            if (transform)
                transform->apply(src, stride, out, target.pitch, width_, 1);
            else
                std::memcpy(out, src, stride);
        }
    }
    return true;
}
