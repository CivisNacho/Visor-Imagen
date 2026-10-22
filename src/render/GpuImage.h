#pragma once

#include "render/GpuDevice.h"

#include <vector>

// Imagen residente en VRAM con su pirámide de niveles (mips) como bitmaps D2D.
class GpuImage {
public:
    // Copia staging→VRAM (DMA), genera los mips en GPU y crea un bitmap por nivel.
    GpuImage(GpuDevice& gpu, const StagingImage& staging);

    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }

    // Nivel más pequeño que sigue siendo >= que el tamaño en pantalla para esa escala.
    ID2D1Bitmap1* levelFor(float scale) const;

private:
    uint32_t width_;
    uint32_t height_;
    std::vector<wil::com_ptr<ID2D1Bitmap1>> levels_;
};
