#include "render/GpuImage.h"

#include <wil/result.h>

#include <algorithm>

GpuImage::GpuImage(GpuDevice& gpu, const StagingImage& staging)
    : width_(staging.width), height_(staging.height) {
    // Niveles hasta que el lado mayor baja de 32 px.
    UINT levelCount = 1;
    while (levelCount < 16 && (std::max(width_, height_) >> levelCount) >= 32)
        ++levelCount;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width_;
    desc.Height = height_;
    desc.MipLevels = levelCount;
    desc.ArraySize = 1;
    desc.Format = kImageFormat;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | (levelCount > 1 ? D3D11_BIND_RENDER_TARGET : 0);
    desc.MiscFlags = levelCount > 1 ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0;

    wil::com_ptr<ID3D11Texture2D> chain;
    THROW_IF_FAILED(gpu.d3d()->CreateTexture2D(&desc, nullptr, chain.put()));

    const auto props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(kImageFormat, D2D1_ALPHA_MODE_PREMULTIPLIED));

    auto guard = gpu.lock();
    auto* ctx = gpu.context();
    ctx->CopySubresourceRegion(chain.get(), 0, 0, 0, 0, staging.texture.get(), 0, nullptr);

    if (levelCount > 1) {
        wil::com_ptr<ID3D11ShaderResourceView> srv;
        THROW_IF_FAILED(gpu.d3d()->CreateShaderResourceView(chain.get(), nullptr, srv.put()));
        ctx->GenerateMips(srv.get());
    }

    // D2D solo ve el nivel 0 de una superficie DXGI, así que cada nivel va a su propia textura.
    for (UINT level = 0; level < levelCount; ++level) {
        wil::com_ptr<ID3D11Texture2D> texture = chain;
        if (levelCount > 1) {
            D3D11_TEXTURE2D_DESC levelDesc = desc;
            levelDesc.Width = std::max(1u, width_ >> level);
            levelDesc.Height = std::max(1u, height_ >> level);
            levelDesc.MipLevels = 1;
            levelDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            levelDesc.MiscFlags = 0;
            texture = nullptr;
            THROW_IF_FAILED(gpu.d3d()->CreateTexture2D(&levelDesc, nullptr, texture.put()));
            ctx->CopySubresourceRegion(texture.get(), 0, 0, 0, 0, chain.get(), level, nullptr);
        }
        wil::com_ptr<ID2D1Bitmap1> bitmap;
        THROW_IF_FAILED(gpu.dc()->CreateBitmapFromDxgiSurface(texture.query<IDXGISurface>().get(), &props,
                                                              bitmap.put()));
        levels_.push_back(std::move(bitmap));
    }
}

ID2D1Bitmap1* GpuImage::levelFor(float scale) const {
    size_t level = 0;
    while (level + 1 < levels_.size() && scale * float(1u << (level + 1)) <= 1.0f)
        ++level;
    return levels_[level].get();
}
