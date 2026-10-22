#pragma once

#include "decode/Decoder.h"
#include "render/GpuDevice.h"

#include <vector>

// Imagen residente en VRAM: uno o varios fotogramas; los estáticos con su pirámide de mips.
// Puede ser una vista previa reducida: se dibuja siempre con el tamaño lógico de la imagen original.
class GpuImage {
public:
    // Copia staging→VRAM (DMA) y, si es estática, genera los mips en GPU.
    GpuImage(GpuDevice& gpu, const std::vector<StagingFrame>& frames, const ImageInfo& info);

    const ImageInfo& info() const { return info_; }
    uint32_t width() const { return info_.width; }
    uint32_t height() const { return info_.height; }
    uint64_t bytes() const { return bytes_; }
    size_t frameCount() const { return frames_.size(); }
    uint32_t frameDelay(size_t frame) const { return frames_[frame].delayMs; }

    // Nivel más pequeño que sigue siendo >= que el tamaño en pantalla para esa escala
    // (escala relativa al tamaño lógico).
    ID2D1Bitmap1* levelFor(float scale, size_t frame = 0) const;

private:
    struct Frame {
        std::vector<wil::com_ptr<ID2D1Bitmap1>> levels;
        uint32_t delayMs;
    };

    ImageInfo info_;
    float pixelRatio_;  // píxeles del nivel 0 por píxel lógico (< 1 en una vista previa)
    uint64_t bytes_ = 0;
    std::vector<Frame> frames_;
};
