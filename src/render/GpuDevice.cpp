#include "render/GpuDevice.h"

#include "render/YuvConverter.h"

#include <dxgi1_6.h>
#include <wil/result.h>

#include <chrono>
#include <format>

namespace {

HRESULT CreateD3D(D3D_DRIVER_TYPE type, UINT flags, ID3D11Device** device, ID3D11DeviceContext** context,
                  IDXGIAdapter* adapter = nullptr) {
    static const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
    };
    return D3D11CreateDevice(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : type, nullptr, flags, levels,
                             ARRAYSIZE(levels), D3D11_SDK_VERSION, device, nullptr, context);
}

// La GPU de alto rendimiento; nullptr si no se puede pedir.
wil::com_ptr<IDXGIAdapter> HighPerformanceAdapter() {
    wil::com_ptr<IDXGIFactory6> factory;
    wil::com_ptr<IDXGIAdapter> adapter;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put()))) ||
        FAILED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(adapter.put()))))
        return nullptr;
    return adapter;
}

}  // namespace

GpuDevice::D3D GpuDevice::CreateD3D11(bool dedicated) {
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#ifndef NDEBUG
    // La capa de depuración solo existe si están instaladas las Graphics Tools.
    if (SUCCEEDED(CreateD3D(D3D_DRIVER_TYPE_NULL, flags | D3D11_CREATE_DEVICE_DEBUG, nullptr, nullptr)))
        flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif
    D3D d3d;
    if (const auto adapter = dedicated ? HighPerformanceAdapter() : nullptr;
        adapter && SUCCEEDED(CreateD3D(D3D_DRIVER_TYPE_HARDWARE, flags, d3d.device.put(), d3d.context.put(), adapter.get())))
        return d3d;
    if (FAILED(CreateD3D(D3D_DRIVER_TYPE_HARDWARE, flags, d3d.device.put(), d3d.context.put())))
        THROW_IF_FAILED(CreateD3D(D3D_DRIVER_TYPE_WARP, flags, d3d.device.put(), d3d.context.put()));
    return d3d;
}

GpuDevice::GpuDevice(D3D d3d) {
    auto last = std::chrono::steady_clock::now();
    const auto step = [&](const char* name) {
        const auto now = std::chrono::steady_clock::now();
        timings += std::format("{}={:.1f} ", name, std::chrono::duration<double, std::milli>(now - last).count());
        last = now;
    };
    if (!d3d.device)
        d3d = CreateD3D11();
    d3d_ = std::move(d3d.device);
    context_ = std::move(d3d.context);
    step("d3d");

    dxgi_ = d3d_.query<IDXGIDevice1>();
    THROW_IF_FAILED(dxgi_->SetMaximumFrameLatency(1));
    wil::com_ptr<IDXGIAdapter> adapter;
    THROW_IF_FAILED(dxgi_->GetAdapter(adapter.put()));
    THROW_IF_FAILED(adapter->GetParent(IID_PPV_ARGS(dxgiFactory_.put())));

    D2D1_FACTORY_OPTIONS options{};
    THROW_IF_FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, options, d2dFactory_.put()));
    multithread_ = d2dFactory_.query<ID2D1Multithread>();
    THROW_IF_FAILED(d2dFactory_->CreateDevice(dxgi_.get(), d2dDevice_.put()));
    THROW_IF_FAILED(d2dDevice_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, dc_.put()));
    dc_->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
    step("d2d");

    THROW_IF_FAILED(DCompositionCreateDevice(dxgi_.get(), IID_PPV_ARGS(dcomp_.put())));
    step("dcomp");
    THROW_IF_FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                        reinterpret_cast<IUnknown**>(dwrite_.put())));
    step("dwrite");
    yuvConverter_ = std::make_unique<YuvConverter>(d3d_.get());
    step("yuv");
}

GpuDevice::~GpuDevice() = default;

StagingImage GpuDevice::createStaging(uint32_t width, uint32_t height, DXGI_FORMAT format) const {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    StagingImage image;
    THROW_IF_FAILED(d3d_->CreateTexture2D(&desc, nullptr, image.texture.put()));
    image.width = width;
    image.height = height;
    return image;
}

void* GpuDevice::map(const StagingImage& image, uint32_t& pitch) const {
    auto guard = lock();
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(image.texture.get(), 0, D3D11_MAP_WRITE, 0, &mapped)))
        return nullptr;
    pitch = mapped.RowPitch;
    return mapped.pData;
}

void GpuDevice::unmap(const StagingImage& image) const {
    auto guard = lock();
    context_->Unmap(image.texture.get(), 0);
}
