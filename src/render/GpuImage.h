#pragma once

#include "decode/Decoder.h"
#include "render/GpuDevice.h"

#include <vector>

// Imagen residente en VRAM con su pirámide de niveles (mips) como bitmaps D2D.
// Puede ser una vista previa reducida: se dibuja siempre con el tamaño lógico de la imagen original.
class GpuImage {
public:
    // Copia staging→VRAM (DMA), genera los mips en GPU y crea un bitmap por nivel.
    GpuImage(GpuDevice& gpu, const StagingImage& staging, const ImageInfo& info);

    const ImageInfo& info() const { return info_; }
    uint32_t width() const { return info_.width; }
    uint32_t height() const { return info_.height; }
    uint64_t bytes() const { return bytes_; }

    // Nivel más pequeño que sigue siendo >= que el tamaño en pantalla para esa escala
    // (escala relativa al tamaño lógico).
    ID2D1Bitmap1* levelFor(float scale) const;

private:
    ImageInfo info_;
    float pixelRatio_;  // píxeles del nivel 0 por píxel lógico (< 1 en una vista previa)
    uint64_t bytes_ = 0;
    std::vector<wil::com_ptr<ID2D1Bitmap1>> levels_;
};
