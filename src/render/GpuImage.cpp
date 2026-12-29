#include "render/GpuImage.h"

#include "app/Trace.h"
#include "render/YuvConverter.h"

#include <wil/resource.h>
#include <wil/result.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

// Textura DEFAULT (solo lectura en shaders) con la copia DMA de una staging. Llamar con el lock.
wil::com_ptr<ID3D11Texture2D> CopyToVram(GpuDevice& gpu, const StagingImage& staging) {
    D3D11_TEXTURE2D_DESC desc{};
    staging.texture->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = 0;
    wil::com_ptr<ID3D11Texture2D> texture;
    THROW_IF_FAILED(gpu.d3d()->CreateTexture2D(&desc, nullptr, texture.put()));
    gpu.context()->CopySubresourceRegion(texture.get(), 0, 0, 0, 0, staging.texture.get(), 0, nullptr);
    return texture;
}

wil::com_ptr<ID2D1Bitmap1> Upload(GpuDevice& gpu, const StagingFrame& frame) {
    wil::com_ptr<ID3D11Texture2D> texture;
    {
        auto guard = gpu.lock();
        if (!frame.yuv) {
            texture = CopyToVram(gpu, frame.planes[0]);
        } else {
            // Planos YUV → VRAM y conversión a BGRA en un pase de GPU.
            wil::com_ptr<ID3D11ShaderResourceView> views[4];
            ID3D11ShaderResourceView* planes[4] = {};
            for (size_t i = 0; i < frame.planes.size() && i < 4; ++i) {
                if (!frame.planes[i].texture)
                    continue;
                const auto plane = CopyToVram(gpu, frame.planes[i]);
                THROW_IF_FAILED(gpu.d3d()->CreateShaderResourceView(plane.get(), nullptr, views[i].put()));
                planes[i] = views[i].get();
            }
            texture = gpu.yuvConverter().convert(gpu.context(), planes, *frame.yuv, frame.width, frame.height);
        }
    }
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    const auto props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(desc.Format, D2D1_ALPHA_MODE_PREMULTIPLIED));
    wil::com_ptr<ID2D1Bitmap1> bitmap;
    THROW_IF_FAILED(gpu.dc()->CreateBitmapFromDxgiSurface(texture.query<IDXGISurface>().get(), &props, bitmap.put()));
    return bitmap;
}

}  // namespace

GpuImage::GpuImage(GpuDevice& gpu, const std::vector<StagingFrame>& frames, const ImageInfo& info)
    : info_(info), pixelRatio_(float(frames.at(0).width) / float(info.width)) {
    for (const auto& staging : frames) {
        frames_.push_back({{Upload(gpu, staging)}, staging.delayMs});
        format_ = frames_.back().levels[0]->GetPixelFormat().format;
        bytes_ += uint64_t(staging.width) * staging.height * bytesPerPixel();
    }
    if (frames_.size() == 1)  // las animaciones no llevan mips: ahorra memoria
        planLevels(frames[0].width, frames[0].height);
}

GpuImage::GpuImage(GpuDevice& gpu, std::shared_ptr<TilePyramid> pyramid, const ImageInfo& info)
    : info_(info), pyramid_(std::move(pyramid)) {
    // La vista general (último nivel de la pirámide) es una imagen normal, con sus mips.
    const auto& overview = pyramid_->levels().back();
    pixelRatio_ = float(overview.width) / float(info.width);
    const auto props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(kImageFormat, D2D1_ALPHA_MODE_PREMULTIPLIED));
    wil::com_ptr<ID2D1Bitmap1> bitmap;
    THROW_IF_FAILED(gpu.dc()->CreateBitmap(D2D1::SizeU(overview.width, overview.height), overview.pixels,
                                           UINT32(overview.pitch), &props, bitmap.put()));
    frames_.push_back({{std::move(bitmap)}, 0});
    planLevels(overview.width, overview.height);
    // La pirámide en RAM y el máximo de tiles en VRAM cuentan para el presupuesto de la caché.
    bytes_ += uint64_t(overview.width) * overview.height * 4 + pyramid_->bytes() + uint64_t(kMaxTiles) * kTileBytes;
}

// Los niveles se crean al ir a dibujarlos (prepare); aquí solo se cuentan. Su memoria se suma entera desde el
// principio: la caché descuenta al soltar la imagen lo mismo que sumó al guardarla.
void GpuImage::planLevels(uint32_t width, uint32_t height) {
    levelCount_ = 1;
    while (levelCount_ < 16 && std::max(width, height) / 2 >= 32) {
        width = std::max(1u, width / 2);
        height = std::max(1u, height / 2);
        bytes_ += uint64_t(width) * height * bytesPerPixel();
        ++levelCount_;
    }
}

size_t GpuImage::levelIndex(float scale) const {
    scale /= pixelRatio_;
    size_t level = 0;
    while (level + 1 < levelCount_ && scale * float(1u << (level + 1)) <= 1.0f)
        ++level;
    return level;
}

void GpuImage::prepare(GpuDevice& gpu, float scale) const {
    auto& levels = frames_[0].levels;
    const size_t needed = levelIndex(scale) + 1;
    if (levels.size() >= needed)
        return;
    VISOR_TRACE_SCOPE("BuildMips", TraceLoggingUInt32(uint32_t(levels.size()), "from"),
                      TraceLoggingUInt32(uint32_t(needed), "to"));
    // Cada nivel es el anterior reducido a la mitad en GPU (bilineal al 50 % = promedio de 2×2),
    // hasta que el lado mayor baja de 32 px. Sin cadena de mips intermedia ni copias extra.
    auto* dc = gpu.dc();
    const auto levelProps = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET, D2D1::PixelFormat(format_, D2D1_ALPHA_MODE_PREMULTIPLIED));
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);  // el destino está sin inicializar
    auto restore = wil::scope_exit([dc] {
        dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
        dc->SetTarget(nullptr);
    });
    while (levels.size() < needed) {
        const auto size = levels.back()->GetPixelSize();
        const uint32_t width = std::max(1u, size.width / 2), height = std::max(1u, size.height / 2);
        wil::com_ptr<ID2D1Bitmap1> level;
        if (FAILED(dc->CreateBitmap(D2D1::SizeU(width, height), nullptr, 0, &levelProps, level.put())))
            return;  // sin memoria de vídeo: se dibuja con el último nivel que haya
        const auto dest = D2D1::RectF(0.0f, 0.0f, float(width), float(height));
        dc->SetTarget(level.get());
        dc->BeginDraw();
        dc->DrawBitmap(levels.back().get(), &dest, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR, nullptr, nullptr);
        if (FAILED(dc->EndDraw()))
            return;
        levels.push_back(std::move(level));
    }
}

ID2D1Bitmap1* GpuImage::levelFor(float scale, size_t frame) const {
    const auto& levels = frames_[frame].levels;
    return levels[std::min(levelIndex(scale), levels.size() - 1)].get();
}

// Copia un tile del nivel con kTileBorder píxeles de los vecinos alrededor (repitiendo el borde
// de la imagen): así el filtrado bilineal/cúbico no deja costuras entre tiles.
wil::com_ptr<ID2D1Bitmap1> GpuImage::uploadTile(ID2D1DeviceContext* dc, const TilePyramid::Level& level, uint32_t tx,
                                               uint32_t ty) const {
    constexpr uint32_t side = kTileSize + 2 * kTileBorder;
    std::vector<uint8_t> pixels(size_t(side) * side * 4);
    const int x0 = int(tx * kTileSize) - int(kTileBorder);
    const int y0 = int(ty * kTileSize) - int(kTileBorder);
    for (uint32_t row = 0; row < side; ++row) {
        const int sy = std::clamp(y0 + int(row), 0, int(level.height) - 1);
        const uint8_t* src = level.pixels + size_t(sy) * level.pitch;
        uint8_t* dst = pixels.data() + size_t(row) * side * 4;
        // Tramo interior de una vez; los bordes, píxel a píxel con recorte.
        const int first = std::max(x0, 0), last = std::min(x0 + int(side), int(level.width));
        if (last > first)
            std::memcpy(dst + size_t(first - x0) * 4, src + size_t(first) * 4, size_t(last - first) * 4);
        for (int col = 0; col < int(side); ++col) {
            const int sx = x0 + col;
            if (sx < first || sx >= last)
                std::memcpy(dst + size_t(col) * 4, src + size_t(std::clamp(sx, 0, int(level.width) - 1)) * 4, 4);
        }
    }
    const auto props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(kImageFormat, D2D1_ALPHA_MODE_PREMULTIPLIED));
    wil::com_ptr<ID2D1Bitmap1> bitmap;
    if (FAILED(dc->CreateBitmap(D2D1::SizeU(side, side), pixels.data(), side * 4, &props, bitmap.put())))
        return nullptr;
    return bitmap;
}

bool GpuImage::drawTiles(ID2D1DeviceContext* dc, const D2D1_MATRIX_3X2_F& transform, D2D1_SIZE_F viewport, float zoom,
                         D2D1_INTERPOLATION_MODE mode, int& uploadBudget) const {
    const auto& levels = pyramid_->levels();
    // El nivel más reducido que aún tiene al menos la resolución de pantalla; la vista general
    // (último nivel) ya está dibujada debajo, así que si basta no hay tiles que poner.
    size_t index = 0;
    while (index + 1 < levels.size() && zoom * float(1u << (index + 1)) <= 1.0f)
        ++index;
    if (index + 1 >= levels.size())
        return true;
    const auto& level = levels[index];
    const float scale = float(1u << index);  // píxeles de la imagen por píxel del nivel

    // Zona visible en coordenadas de la imagen.
    D2D1::Matrix3x2F inverse = *D2D1::Matrix3x2F::ReinterpretBaseType(&transform);
    if (!inverse.Invert())
        return true;
    float minX = INFINITY, minY = INFINITY, maxX = -INFINITY, maxY = -INFINITY;
    for (const D2D1_POINT_2F corner : {D2D1::Point2F(0, 0), D2D1::Point2F(viewport.width, 0),
                                       D2D1::Point2F(0, viewport.height), D2D1::Point2F(viewport.width, viewport.height)}) {
        const auto p = inverse.TransformPoint(corner);
        minX = std::min(minX, p.x), maxX = std::max(maxX, p.x);
        minY = std::min(minY, p.y), maxY = std::max(maxY, p.y);
    }
    const float span = kTileSize * scale;
    const auto tilesX = int((level.width + kTileSize - 1) / kTileSize);
    const auto tilesY = int((level.height + kTileSize - 1) / kTileSize);
    const int tx0 = std::clamp(int(std::floor(minX / span)), 0, tilesX - 1);
    const int tx1 = std::clamp(int(std::floor(maxX / span)), 0, tilesX - 1);
    const int ty0 = std::clamp(int(std::floor(minY / span)), 0, tilesY - 1);
    const int ty1 = std::clamp(int(std::floor(maxY / span)), 0, tilesY - 1);

    ++clock_;
    bool complete = true;
    // Bordes sin antialias: los tiles encajan exactamente sin líneas entre ellos.
    dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
    for (int ty = ty0; ty <= ty1; ++ty) {
        for (int tx = tx0; tx <= tx1; ++tx) {
            const uint64_t key = (uint64_t(index) << 48) | (uint64_t(ty) << 24) | uint64_t(tx);
            auto it = tiles_.find(key);
            if (it == tiles_.end()) {
                if (uploadBudget <= 0) {
                    complete = false;  // se queda la vista general debajo; llegará en el siguiente fotograma
                    continue;
                }
                --uploadBudget;
                auto bitmap = uploadTile(dc, level, uint32_t(tx), uint32_t(ty));
                if (!bitmap)
                    continue;
                it = tiles_.emplace(key, Tile{std::move(bitmap), 0}).first;
            }
            it->second.lastUse = clock_;
            const float contentW = float(std::min(kTileSize, level.width - uint32_t(tx) * kTileSize));
            const float contentH = float(std::min(kTileSize, level.height - uint32_t(ty) * kTileSize));
            const auto dest = D2D1::RectF(tx * span, ty * span, std::min((tx * kTileSize + contentW) * scale, float(info_.width)),
                                          std::min((ty * kTileSize + contentH) * scale, float(info_.height)));
            const auto source = D2D1::RectF(float(kTileBorder), float(kTileBorder), kTileBorder + contentW, kTileBorder + contentH);
            dc->DrawBitmap(it->second.bitmap.get(), &dest, 1.0f, mode, &source, nullptr);
        }
    }
    dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    // LRU: nunca se expulsa un tile usado en este fotograma.
    while (tiles_.size() > kMaxTiles) {
        auto oldest = std::ranges::min_element(tiles_, {}, [](const auto& entry) { return entry.second.lastUse; });
        if (oldest->second.lastUse == clock_)
            break;
        tiles_.erase(oldest);
    }
    return complete;
}
