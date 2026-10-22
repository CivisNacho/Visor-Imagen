#pragma once

#include "decode/Decoder.h"

#include <cstring>
#include <vector>

class ColorTransform;

// Photoshop PSD/PSB: imagen compuesta ("merged image data"), sin capas. 1/8/16/32 bits,
// modos Bitmap, Gris, Indexado, RGB, CMYK, Multicanal, Duotono y Lab; sin comprimir o RLE.
// Si el archivo no trae una compuesta real, se usa la miniatura JPEG (recurso 1036).
// Se ejecuta solo en el proceso aislado: es un parser propio de un formato no confiable.
class PsdDecoder final : public IDecoder {
public:
    static bool Probe(std::span<const uint8_t> bytes) {
        return bytes.size() >= 4 && std::memcmp(bytes.data(), "8BPS", 4) == 0;
    }

    explicit PsdDecoder(std::span<const uint8_t> bytes) : bytes_(bytes) {}

    bool readInfo(ImageInfo& info) override;
    // Muestreo de 1 de cada N píxeles: vista previa de PSB gigantes sin decodificar todo a la vez.
    uint32_t maxScaleDenominator() const override { return useThumbnail_ ? 1 : 8; }
    bool decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) override;

    bool isPsb() const { return psb_; }
    bool usesThumbnail() const { return useThumbnail_; }

private:
    // Buffers de trabajo de un hilo: filas comprimidas, canales a 8 bits y salida BGRA.
    struct RowBuffers {
        RowBuffers(uint32_t channels, size_t rowBytes, uint32_t outWidth);
        std::vector<std::vector<uint8_t>> lines, channel;
        std::vector<uint8_t> source, out;
    };

    bool decodeThumbnail(const DecodeTarget& target) const;
    bool readRow(uint32_t channel, uint32_t y, std::vector<uint8_t>& line, const uint8_t*& row) const;
    void extract(const uint8_t* row, uint8_t* out, uint32_t outWidth, uint32_t step, bool isAlpha) const;
    void convertRow(uint32_t y, uint32_t step, uint32_t outWidth, const ColorTransform* transform, RowBuffers& buffers) const;

    std::span<const uint8_t> bytes_;
    bool psb_ = false;
    uint32_t channels_ = 0, width_ = 0, height_ = 0, depth_ = 0, mode_ = 0;
    uint32_t used_ = 0;  // canales que se leen (color + alfa)
    bool alpha_ = false;
    std::span<const uint8_t> palette_, icc_, thumbnail_;
    bool useThumbnail_ = false;
    uint32_t thumbWidth_ = 0, thumbHeight_ = 0;

    uint32_t compression_ = 0;   // 0 sin comprimir, 1 RLE (PackBits)
    size_t data_ = 0;            // inicio de los datos de píxeles
    size_t rowBytes_ = 0;
    std::vector<uint64_t> rowOffsets_;  // RLE: inicio de cada fila de cada canal usado (+1 final)
};
