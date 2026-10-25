#pragma once

#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <wil/com.h>

#include "decode/Decoder.h"

#include <cstdint>
#include <memory>
#include <string>

class YuvConverter;

// Formato de las imágenes en GPU: BGRA8 premultiplicado; las HDR en una pantalla HDR, RGBA float 16.
inline constexpr DXGI_FORMAT kImageFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
inline constexpr DXGI_FORMAT kHdrImageFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;

inline DXGI_FORMAT DxgiFormat(PixelFormat format) {
    return format == PixelFormat::Rgba16F ? kHdrImageFormat : kImageFormat;
}

// Textura en RAM visible por la GPU donde los decodificadores escriben directamente.
struct StagingImage {
    wil::com_ptr<ID3D11Texture2D> texture;
    uint32_t width = 0;
    uint32_t height = 0;
};

// Exclusión mutua sobre el contexto inmediato D3D11, compartida con Direct2D.
class GpuLock {
public:
    explicit GpuLock(ID2D1Multithread* mt) : mt_(mt) { mt_->Enter(); }
    ~GpuLock() { mt_->Leave(); }
    GpuLock(const GpuLock&) = delete;
    GpuLock& operator=(const GpuLock&) = delete;

private:
    ID2D1Multithread* mt_;
};

class GpuDevice {
public:
    struct D3D {
        wil::com_ptr<ID3D11Device> device;
        wil::com_ptr<ID3D11DeviceContext> context;
    };
    // Solo el dispositivo D3D11 (lo lento: 100–200 ms en el driver). Se puede llamar desde otro hilo.
    // La GPU que elija Windows (en portátiles con dos, la integrada salvo que el usuario configure otra);
    // con `dedicated`, la de alto rendimiento. Medido: la dedicada abre 20–55 ms más lento (copias por PCIe
    // hacia la pantalla de la integrada) y gasta menos RAM.
    static D3D CreateD3D11(bool dedicated = false);

    // Con `d3d` vacío crea también el dispositivo D3D11.
    explicit GpuDevice(D3D d3d = {});
    ~GpuDevice();

    ID3D11Device* d3d() const { return d3d_.get(); }
    ID3D11DeviceContext* context() const { return context_.get(); }
    IDXGIDevice1* dxgi() const { return dxgi_.get(); }
    IDXGIFactory2* dxgiFactory() const { return dxgiFactory_.get(); }
    ID2D1DeviceContext* dc() const { return dc_.get(); }
    IDCompositionDevice* dcomp() const { return dcomp_.get(); }
    IDWriteFactory* dwrite() const { return dwrite_.get(); }

    GpuLock lock() const { return GpuLock(multithread_.get()); }

    const YuvConverter& yuvConverter() const { return *yuvConverter_; }

    // Duración de cada paso de la creación (modo --bench).
    std::string timings;

    // Seguros desde cualquier hilo.
    StagingImage createStaging(uint32_t width, uint32_t height, DXGI_FORMAT format = kImageFormat) const;
    // Devuelve memoria write-combined: solo escribir, nunca leer. nullptr si falla.
    void* map(const StagingImage& image, uint32_t& pitch) const;
    void unmap(const StagingImage& image) const;

private:
    wil::com_ptr<ID3D11Device> d3d_;
    wil::com_ptr<ID3D11DeviceContext> context_;
    wil::com_ptr<IDXGIDevice1> dxgi_;
    wil::com_ptr<IDXGIFactory2> dxgiFactory_;
    wil::com_ptr<ID2D1Factory1> d2dFactory_;
    wil::com_ptr<ID2D1Multithread> multithread_;
    wil::com_ptr<ID2D1Device> d2dDevice_;
    wil::com_ptr<ID2D1DeviceContext> dc_;
    wil::com_ptr<IDCompositionDevice> dcomp_;
    wil::com_ptr<IDWriteFactory> dwrite_;
    std::unique_ptr<YuvConverter> yuvConverter_;
};
