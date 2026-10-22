#pragma once

#include "decode/Decoder.h"

#include <vector>

struct heif_context;
struct heif_image_handle;

// HEIC/HEIF (HEVC) con libheif + libde265, enlazadas como DLL (LGPL). Solo en el proceso aislado.
// libheif aplica irot/imir, rejillas y el canal alfa auxiliar. El color SDR (ICC o nclx P3/BT.2020)
// se convierte a sRGB con lcms2; el HDR (PQ/HLG, típico de los .HIF de cámara) se decodifica a
// 10/12 bits y se lleva a SDR con la misma curva que AVIF y JPEG XL.
class HeifDecoder final : public IDecoder {
public:
    explicit HeifDecoder(std::span<const uint8_t> bytes);
    ~HeifDecoder() override;

    bool readInfo(ImageInfo& info) override;
    bool decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) override;
    bool supportsHdrOutput() const override { return transfer_ != Transfer::Srgb && icc_.empty(); }

private:
    std::span<const uint8_t> bytes_;
    heif_context* context_ = nullptr;
    heif_image_handle* handle_ = nullptr;
    bool alpha_ = false;
    bool premultiplied_ = false;
    std::vector<uint8_t> icc_;
    Primaries primaries_ = Primaries::Bt709;
    Transfer transfer_ = Transfer::Srgb;
};
