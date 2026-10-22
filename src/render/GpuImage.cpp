#include "render/GpuImage.h"

#include <wil/resource.h>
#include <wil/result.h>

#include <algorithm>

namespace {

wil::com_ptr<ID2D1Bitmap1> Upload(GpuDevice& gpu, const StagingImage& staging) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = staging.width;
    desc.Height = staging.height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = kImageFormat;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    wil::com_ptr<ID3D11Texture2D> texture;
    THROW_IF_FAILED(gpu.d3d()->CreateTexture2D(&desc, nullptr, texture.put()));
    {
        auto guard = gpu.lock();
        gpu.context()->CopySubresourceRegion(texture.get(), 0, 0, 0, 0, staging.texture.get(), 0, nullptr);
    }
    const auto props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(kImageFormat, D2D1_ALPHA_MODE_PREMULTIPLIED));
    wil::com_ptr<ID2D1Bitmap1> bitmap;
    THROW_IF_FAILED(gpu.dc()->CreateBitmapFromDxgiSurface(texture.query<IDXGISurface>().get(), &props, bitmap.put()));
    return bitmap;
}

}  // namespace

GpuImage::GpuImage(GpuDevice& gpu, const std::vector<StagingFrame>& frames, const ImageInfo& info)
    : info_(info), pixelRatio_(float(frames.at(0).image.width) / float(info.width)) {
    for (const auto& staging : frames) {
        frames_.push_back({{Upload(gpu, staging.image)}, staging.delayMs});
        bytes_ += uint64_t(staging.image.width) * staging.image.height * 4;
    }
    if (frames_.size() > 1)
        return;  // las animaciones no llevan mips: ahorra memoria y tiempo de subida

    // Cada nivel es el anterior reducido a la mitad en GPU (bilineal al 50 % = promedio de 2×2),
    // hasta que el lado mayor baja de 32 px. Sin cadena de mips intermedia ni copias extra.
    auto& levels = frames_[0].levels;
    uint32_t width = frames[0].image.width;
    uint32_t height = frames[0].image.height;
    auto* dc = gpu.dc();
    const auto levelProps = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET, D2D1::PixelFormat(kImageFormat, D2D1_ALPHA_MODE_PREMULTIPLIED));
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);  // el destino está sin inicializar
    auto restore = wil::scope_exit([dc] {
        dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
        dc->SetTarget(nullptr);
    });
    while (levels.size() < 16 && std::max(width, height) / 2 >= 32) {
        width = std::max(1u, width / 2);
        height = std::max(1u, height / 2);
        wil::com_ptr<ID2D1Bitmap1> level;
        THROW_IF_FAILED(dc->CreateBitmap(D2D1::SizeU(width, height), nullptr, 0, &levelProps, level.put()));
        const auto dest = D2D1::RectF(0.0f, 0.0f, float(width), float(height));
        dc->SetTarget(level.get());
        dc->BeginDraw();
        dc->DrawBitmap(levels.back().get(), &dest, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR, nullptr, nullptr);
        THROW_IF_FAILED(dc->EndDraw());
        levels.push_back(std::move(level));
        bytes_ += uint64_t(width) * height * 4;
    }
}

ID2D1Bitmap1* GpuImage::levelFor(float scale, size_t frame) const {
    const auto& levels = frames_[frame].levels;
    scale /= pixelRatio_;
    size_t level = 0;
    while (level + 1 < levels.size() && scale * float(1u << (level + 1)) <= 1.0f)
        ++level;
    return levels[level].get();
}
