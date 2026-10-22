#pragma once

#include "decode/Decoder.h"

#include <wincodec.h>
#include <wil/com.h>

#include <vector>

// Windows Imaging Component: respaldo para TIFF, BMP, ICO, JPEG XR, DDS y cualquier códec
// instalado en el sistema. Requiere COM inicializado en el hilo.
class WicDecoder final : public IDecoder {
public:
    // nullptr si ningún códec de WIC reconoce el archivo.
    static std::unique_ptr<IDecoder> Create(std::span<const uint8_t> bytes);

    bool readInfo(ImageInfo& info) override;
    bool decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) override;

private:
    WicDecoder() = default;

    wil::com_ptr<IWICImagingFactory> factory_;
    wil::com_ptr<IWICStream> stream_;
    wil::com_ptr<IWICBitmapDecoder> decoder_;
    wil::com_ptr<IWICBitmapFrameDecode> frame_;
    const wchar_t* format_ = L"WIC";
    std::vector<uint8_t> icc_;
};
