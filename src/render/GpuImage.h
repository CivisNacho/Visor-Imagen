#pragma once

#include "decode/Decoder.h"
#include "render/GpuDevice.h"
#include "render/TilePyramid.h"

#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

// Un fotograma decodificado en texturas staging, listo para subir a VRAM.
struct StagingFrame {
    std::vector<StagingImage> planes;  // BGRA8: uno; YUV: Y, U, V, A (los ausentes, vacíos)
    std::optional<YuvLayout> yuv;
    uint32_t width = 0, height = 0;    // tamaño decodificado (menor que el lógico en una vista previa)
    uint32_t delayMs = 0;              // 0 en imágenes estáticas
};

// Imagen residente en VRAM: uno o varios fotogramas; los estáticos con su pirámide de mips, que se crea según se usa.
// Puede ser una vista previa reducida: se dibuja siempre con el tamaño lógico de la imagen original.
class GpuImage {
public:
    // Copia staging→VRAM (DMA).
    GpuImage(GpuDevice& gpu, const std::vector<StagingFrame>& frames, const ImageInfo& info);
    // Imagen teselada: sube la vista general; los tiles se suben al dibujar, según se ven.
    GpuImage(GpuDevice& gpu, std::shared_ptr<TilePyramid> pyramid, const ImageInfo& info);

    bool tiled() const { return pyramid_ != nullptr; }
    float pixelRatio() const { return pixelRatio_; }
    // Dibuja, encima de la vista general, los tiles del nivel adecuado que cubren la vista, subiendo
    // como mucho `uploadBudget` nuevos. false si faltó alguno (hay que dibujar otro fotograma).
    bool drawTiles(ID2D1DeviceContext* dc, const D2D1_MATRIX_3X2_F& transform, D2D1_SIZE_F viewport, float zoom,
                   D2D1_INTERPOLATION_MODE mode, int& uploadBudget) const;

    const ImageInfo& info() const { return info_; }
    uint32_t width() const { return info_.width; }
    uint32_t height() const { return info_.height; }
    uint64_t bytes() const { return bytes_; }
    // En RGBA float 16 (HDR para una pantalla HDR) en vez de BGRA8.
    bool hdrPixels() const { return format_ == kHdrImageFormat; }
    size_t frameCount() const { return frames_.size(); }
    uint32_t frameDelay(size_t frame) const { return frames_[frame].delayMs; }

    // Crea en GPU los niveles que falten para dibujar a esa escala. Antes de BeginDraw. Con la vista ajustada hacen
    // falta uno o dos; crear los seis o más de cada imagen al subirla detenía la interfaz varios milisegundos.
    void prepare(GpuDevice& gpu, float scale) const;
    // Nivel más pequeño que sigue siendo >= que el tamaño en pantalla para esa escala
    // (escala relativa al tamaño lógico).
    ID2D1Bitmap1* levelFor(float scale, size_t frame = 0) const;

private:
    struct Frame {
        std::vector<wil::com_ptr<ID2D1Bitmap1>> levels;
        uint32_t delayMs;
    };
    struct Tile {
        wil::com_ptr<ID2D1Bitmap1> bitmap;
        uint64_t lastUse;
    };

    static constexpr uint32_t kTileSize = 512;
    static constexpr uint32_t kTileBorder = 2;  // cubre el soporte del filtro cúbico
    static constexpr size_t kMaxTiles = 160;    // ~170 MB de VRAM
    static constexpr uint64_t kTileBytes = uint64_t(kTileSize + 2 * kTileBorder) * (kTileSize + 2 * kTileBorder) * 4;

    void planLevels(uint32_t width, uint32_t height);
    size_t levelIndex(float scale) const;
    wil::com_ptr<ID2D1Bitmap1> uploadTile(ID2D1DeviceContext* dc, const TilePyramid::Level& level, uint32_t tx,
                                          uint32_t ty) const;

    uint32_t bytesPerPixel() const { return hdrPixels() ? 8 : 4; }

    ImageInfo info_;
    DXGI_FORMAT format_ = kImageFormat;
    float pixelRatio_ = 1;  // píxeles del nivel 0 por píxel lógico (< 1 en vista previa o vista general)
    uint64_t bytes_ = 0;
    size_t levelCount_ = 1;               // niveles posibles, creados o no
    mutable std::vector<Frame> frames_;   // sus niveles se crean al dibujar (por eso mutable)
    std::shared_ptr<TilePyramid> pyramid_;
    // Caché de tiles en VRAM: se rellena al dibujar (por eso mutable).
    mutable std::unordered_map<uint64_t, Tile> tiles_;
    mutable uint64_t clock_ = 0;
};
