#include "decode/WicDecoder.h"

#include "decode/ColorManager.h"
#include "decode/Parallel.h"

#include <propvarutil.h>

#include <algorithm>
#include <cstring>

namespace {

const wchar_t* FormatName(const GUID& container) {
    if (container == GUID_ContainerFormatTiff)
        return L"TIFF";
    if (container == GUID_ContainerFormatBmp)
        return L"BMP";
    if (container == GUID_ContainerFormatIco)
        return L"ICO";
    if (container == GUID_ContainerFormatWmp)
        return L"JPEG XR";
    if (container == GUID_ContainerFormatDds)
        return L"DDS";
    if (container == GUID_ContainerFormatHeif)
        return L"HEIF (WIC)";
    return L"WIC";
}

}  // namespace

std::unique_ptr<IDecoder> WicDecoder::Create(std::span<const uint8_t> bytes) {
    std::unique_ptr<WicDecoder> d(new WicDecoder());
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(d->factory_.put()))) ||
        FAILED(d->factory_->CreateStream(d->stream_.put())) ||
        FAILED(d->stream_->InitializeFromMemory(const_cast<BYTE*>(bytes.data()), DWORD(bytes.size()))) ||
        FAILED(d->factory_->CreateDecoderFromStream(d->stream_.get(), nullptr, WICDecodeMetadataCacheOnDemand,
                                                    d->decoder_.put())))
        return nullptr;
    return d;
}

bool WicDecoder::readInfo(ImageInfo& info) {
    GUID container{};
    UINT frameCount = 0;
    if (FAILED(decoder_->GetContainerFormat(&container)) || FAILED(decoder_->GetFrameCount(&frameCount)) ||
        frameCount == 0)
        return false;
    format_ = FormatName(container);

    // ICO guarda varios tamaños: se elige el mayor. En el resto (TIFF multipágina), la primera.
    UINT best = 0;
    uint64_t bestArea = 0;
    for (UINT i = 0; i < (container == GUID_ContainerFormatIco ? frameCount : 1); ++i) {
        wil::com_ptr<IWICBitmapFrameDecode> frame;
        UINT w = 0, h = 0;
        if (SUCCEEDED(decoder_->GetFrame(i, frame.put())) && SUCCEEDED(frame->GetSize(&w, &h)) &&
            uint64_t(w) * h > bestArea) {
            best = i;
            bestArea = uint64_t(w) * h;
        }
    }
    UINT width = 0, height = 0;
    if (FAILED(decoder_->GetFrame(best, frame_.put())) || FAILED(frame_->GetSize(&width, &height)) || !width || !height)
        return false;

    wil::com_ptr<IWICMetadataQueryReader> metadata;
    if (SUCCEEDED(frame_->GetMetadataQueryReader(metadata.put()))) {
        PROPVARIANT value;
        PropVariantInit(&value);
        if (SUCCEEDED(metadata->GetMetadataByName(L"System.Photo.Orientation", &value)) && value.vt == VT_UI2 &&
            value.uiVal >= 1 && value.uiVal <= 8)
            info.orientation = uint8_t(value.uiVal);
        PropVariantClear(&value);
    }

    wil::com_ptr<IWICColorContext> context;
    UINT contexts = 0;
    if (SUCCEEDED(factory_->CreateColorContext(context.put()))) {
        IWICColorContext* list[] = {context.get()};
        WICColorContextType type{};
        UINT size = 0;
        if (SUCCEEDED(frame_->GetColorContexts(1, list, &contexts)) && contexts > 0 &&
            SUCCEEDED(context->GetType(&type)) && type == WICColorContextProfile &&
            SUCCEEDED(context->GetProfileBytes(0, nullptr, &size)) && size > 0) {
            icc_.resize(size);
            if (FAILED(context->GetProfileBytes(size, icc_.data(), &size)))
                icc_.clear();
        }
    }

    info.width = width;
    info.height = height;
    info.hasAlpha = true;
    info.format = format_;
    return true;
}

bool WicDecoder::decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) {
    if (denominator != 1 || stop.stop_requested())
        return false;
    UINT width = 0, height = 0;
    if (FAILED(frame_->GetSize(&width, &height)))
        return false;
    const auto transform = ColorTransform::Create(icc_, ColorInput::Bgra8);

    wil::com_ptr<IWICBitmapSource> source;
    if (!transform) {
        // Camino directo: el conversor de WIC escribe BGRA premultiplicado en la textura.
        if (FAILED(WICConvertBitmapSource(GUID_WICPixelFormat32bppPBGRA, frame_.get(), source.put())))
            return false;
        // Por bandas: el tamaño del búfer de CopyPixels es de 32 bits, y una imagen teselada llega a 4 GB.
        const UINT bandRows = std::max(1u, UINT((1u << 30) / target.pitch));
        for (UINT y = 0; y < height; y += bandRows) {
            if (stop.stop_requested())
                return false;
            const WICRect band{0, INT(y), INT(width), INT(std::min(bandRows, height - y))};
            if (FAILED(source->CopyPixels(&band, target.pitch, target.pitch * UINT(band.Height), target.data + size_t(y) * target.pitch)))
                return false;
        }
        return true;
    }
    const UINT stride = width * 4;
    std::vector<uint8_t> bgra(size_t(stride) * height);
    if (FAILED(WICConvertBitmapSource(GUID_WICPixelFormat32bppBGRA, frame_.get(), source.put())) ||
        FAILED(source->CopyPixels(nullptr, stride, UINT(bgra.size()), bgra.data())))
        return false;
    ParallelRows(width, height, [&](uint32_t y0, uint32_t y1) {
        std::vector<uint8_t> row(stride);
        for (uint32_t y = y0; y < y1; ++y) {
            transform->apply(bgra.data() + size_t(y) * stride, stride, row.data(), stride, width, 1);
            PremultiplyBgra(row.data(), width);
            std::memcpy(target.data + size_t(y) * target.pitch, row.data(), stride);
        }
    });
    return true;
}
