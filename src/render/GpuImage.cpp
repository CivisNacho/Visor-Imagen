#include "render/GpuImage.h"

#include <wil/resource.h>
#include <wil/result.h>

#include <algorithm>

GpuImage::GpuImage(GpuDevice& gpu, const StagingImage& staging, const ImageInfo& info)
    : info_(info), pixelRatio_(float(staging.width) / float(info.width)) {
    uint32_t width = staging.width;
    uint32_t height = staging.height;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = kImageFormat;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    wil::com_ptr<ID3D11Texture2D> base;
    THROW_IF_FAILED(gpu.d3d()->CreateTexture2D(&desc, nullptr, base.put()));
    {
        auto guard = gpu.lock();
        gpu.context()->CopySubresourceRegion(base.get(), 0, 0, 0, 0, staging.texture.get(), 0, nullptr);
    }

    auto* dc = gpu.dc();
    const auto pixelFormat = D2D1::PixelFormat(kImageFormat, D2D1_ALPHA_MODE_PREMULTIPLIED);
    const auto baseProps = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, pixelFormat);
    wil::com_ptr<ID2D1Bitmap1> bitmap;
    THROW_IF_FAILED(dc->CreateBitmapFromDxgiSurface(base.query<IDXGISurface>().get(), &baseProps, bitmap.put()));
    levels_.push_back(std::move(bitmap));
    bytes_ = uint64_t(width) * height * 4;

    // Cada nivel es el anterior reducido a la mitad en GPU (bilineal al 50 % = promedio de 2×2),
    // hasta que el lado mayor baja de 32 px. Sin cadena de mips intermedia ni copias extra.
    const auto levelProps = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, pixelFormat);
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);  // el destino está sin inicializar
    auto restore = wil::scope_exit([dc] {
        dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
        dc->SetTarget(nullptr);
    });
    while (levels_.size() < 16 && std::max(width, height) / 2 >= 32) {
        width = std::max(1u, width / 2);
        height = std::max(1u, height / 2);
        wil::com_ptr<ID2D1Bitmap1> level;
        THROW_IF_FAILED(dc->CreateBitmap(D2D1::SizeU(width, height), nullptr, 0, &levelProps, level.put()));
        const auto dest = D2D1::RectF(0.0f, 0.0f, float(width), float(height));
        dc->SetTarget(level.get());
        dc->BeginDraw();
        dc->DrawBitmap(levels_.back().get(), &dest, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR, nullptr, nullptr);
        THROW_IF_FAILED(dc->EndDraw());
        levels_.push_back(std::move(level));
        bytes_ += uint64_t(width) * height * 4;
    }
}

ID2D1Bitmap1* GpuImage::levelFor(float scale) const {
    scale /= pixelRatio_;
    size_t level = 0;
    while (level + 1 < levels_.size() && scale * float(1u << (level + 1)) <= 1.0f)
        ++level;
    return levels_[level].get();
}
