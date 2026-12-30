#include "render/Renderer.h"

#include "app/Trace.h"
#include "decode/ColorManager.h"
#include "render/GpuImage.h"
#include "render/YuvConverter.h"
#include "shaders/OutputPs.h"
#include "shaders/YuvVs.h"
#include "ui/Overlay.h"

#include <DirectXPackedVector.h>
#include <dxgi1_4.h>
#include <wincodec.h>
#include <wil/resource.h>
#include <wil/result.h>

#include <algorithm>
#include <chrono>
#include <climits>
#include <format>

namespace {
constexpr UINT kSwapChainFlags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
constexpr DXGI_FORMAT kSdrFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
constexpr DXGI_FORMAT kHdrFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr uint32_t kLutSize = 33;
constexpr float kScRgbWhiteNits = 80.0f;  // 1.0 en scRGB

// Debe coincidir con el cbuffer de Output.hlsl.
struct OutputParams {
    uint32_t mode;
    float sdrScale;
    float displayPeak;
    float contentPeak;
    float lutScale;
    float lutOffset;
    float padding[2];
};
static_assert(sizeof(OutputParams) == 32);
}  // namespace

Renderer::Renderer(GpuDevice& gpu, HWND hwnd, UINT width, UINT height)
    : gpu_(gpu), width_(std::max(1u, width)), height_(std::max(1u, height)) {
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = width_;
    desc.Height = height_;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    // Premultiplicado para que el fondo Mica se vea a través de las zonas transparentes.
    desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    // Con el waitable, Present no bloquea: la espera ocurre antes de dibujar y fuera del lock de GPU.
    desc.Flags = kSwapChainFlags;
    THROW_IF_FAILED(gpu_.dxgiFactory()->CreateSwapChainForComposition(gpu_.d3d(), &desc, nullptr, swapChain_.put()));
    auto swapChain2 = swapChain_.query<IDXGISwapChain2>();
    THROW_IF_FAILED(swapChain2->SetMaximumFrameLatency(1));
    frameLatency_.reset(swapChain2->GetFrameLatencyWaitableObject());

    auto* dcomp = gpu_.dcomp();
    THROW_IF_FAILED(dcomp->CreateTargetForHwnd(hwnd, TRUE, compositionTarget_.put()));
    THROW_IF_FAILED(dcomp->CreateVisual(visual_.put()));
    THROW_IF_FAILED(visual_->SetContent(swapChain_.get()));
    THROW_IF_FAILED(compositionTarget_->SetRoot(visual_.get()));
    THROW_IF_FAILED(dcomp->Commit());

    THROW_IF_FAILED(gpu_.dc()->CreateSolidColorBrush(D2D1::ColorF(0xFFFFFF, 0.75f), textBrush_.put()));

    auto* d3d = gpu_.d3d();
    THROW_IF_FAILED(d3d->CreateVertexShader(kYuvVs, sizeof(kYuvVs), nullptr, outputVs_.put()));
    THROW_IF_FAILED(d3d->CreatePixelShader(kOutputPs, sizeof(kOutputPs), nullptr, outputPs_.put()));
    D3D11_SAMPLER_DESC sampler{};
    sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.MaxLOD = D3D11_FLOAT32_MAX;
    THROW_IF_FAILED(d3d->CreateSamplerState(&sampler, sampler_.put()));
    D3D11_BUFFER_DESC buffer{};
    buffer.ByteWidth = sizeof(OutputParams);
    buffer.Usage = D3D11_USAGE_DEFAULT;
    buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    THROW_IF_FAILED(d3d->CreateBuffer(&buffer, nullptr, constants_.put()));

    createTarget();
    setDpi(96);
}

wil::com_ptr<ID3D11Texture2D> Renderer::createTexture(UINT width, UINT height, DXGI_FORMAT format, UINT bind) const {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = bind;
    wil::com_ptr<ID3D11Texture2D> texture;
    THROW_IF_FAILED(gpu_.d3d()->CreateTexture2D(&desc, nullptr, texture.put()));
    return texture;
}

void Renderer::setDisplay(const DisplayInfo& display) {
    if (display == display_ && (backBufferView_ || target_))
        return;
    display_ = display;
    lutView_.reset();
    if (!display.hdr && !display.icc.empty()) {
        // sRGB → perfil del monitor: LUT 3D de 33³ en float 16 (RGBA16 unorm basta y filtra igual).
        const auto lut = BuildDisplayLut(display.icc, kLutSize);
        if (!lut.empty()) {
            D3D11_TEXTURE3D_DESC desc{};
            desc.Width = desc.Height = desc.Depth = kLutSize;
            desc.MipLevels = 1;
            desc.Format = DXGI_FORMAT_R16G16B16A16_UNORM;
            desc.Usage = D3D11_USAGE_IMMUTABLE;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            const D3D11_SUBRESOURCE_DATA data{lut.data(), kLutSize * 8, kLutSize * kLutSize * 8};
            wil::com_ptr<ID3D11Texture3D> texture;
            if (SUCCEEDED(gpu_.d3d()->CreateTexture3D(&desc, &data, texture.put())))
                gpu_.d3d()->CreateShaderResourceView(texture.get(), nullptr, lutView_.put());
        }
    }
    hdrOutput_ = display.hdr;

    gpu_.dc()->SetTarget(nullptr);
    target_.reset();
    sceneBitmap_.reset();
    sceneView_.reset();
    backBufferView_.reset();
    {
        auto guard = gpu_.lock();
        gpu_.context()->ClearState();
        gpu_.context()->Flush();
        THROW_IF_FAILED(swapChain_->ResizeBuffers(0, width_, height_, hdrOutput_ ? kHdrFormat : kSdrFormat, kSwapChainFlags));
        if (auto swapChain3 = swapChain_.try_query<IDXGISwapChain3>())
            swapChain3->SetColorSpace1(hdrOutput_ ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                                                  : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    }
    createTarget();
}

Renderer::~Renderer() {
    gpu_.dc()->SetTarget(nullptr);
}

void Renderer::createTarget() {
    if (!composited()) {
        wil::com_ptr<IDXGISurface> surface;
        THROW_IF_FAILED(swapChain_->GetBuffer(0, IID_PPV_ARGS(surface.put())));
        const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                                                   D2D1::PixelFormat(kSdrFormat, D2D1_ALPHA_MODE_PREMULTIPLIED));
        THROW_IF_FAILED(gpu_.dc()->CreateBitmapFromDxgiSurface(surface.get(), &props, target_.put()));
        return;
    }
    // D2D dibuja en la intermedia; el pase final escribe en el back buffer (en D3D11 el búfer 0 es
    // siempre el que toca dibujar, así que la vista sirve para todos los fotogramas).
    const DXGI_FORMAT format = hdrOutput_ ? kHdrFormat : kSdrFormat;
    const auto scene = createTexture(width_, height_, format, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    THROW_IF_FAILED(gpu_.d3d()->CreateShaderResourceView(scene.get(), nullptr, sceneView_.put()));
    const auto props =
        D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, D2D1::PixelFormat(format, D2D1_ALPHA_MODE_PREMULTIPLIED));
    THROW_IF_FAILED(gpu_.dc()->CreateBitmapFromDxgiSurface(scene.query<IDXGISurface>().get(), &props, sceneBitmap_.put()));
    wil::com_ptr<ID3D11Texture2D> backBuffer;
    THROW_IF_FAILED(swapChain_->GetBuffer(0, IID_PPV_ARGS(backBuffer.put())));
    THROW_IF_FAILED(gpu_.d3d()->CreateRenderTargetView(backBuffer.get(), nullptr, backBufferView_.put()));
}

void Renderer::composite(ID3D11ShaderResourceView* scene, ID3D11RenderTargetView* output, UINT width, UINT height,
                         float contentPeakNits) const {
    OutputParams params{};
    params.mode = hdrOutput_ ? 1 : 2;
    params.sdrScale = display_.sdrWhiteNits / kScRgbWhiteNits;
    params.displayPeak = display_.maxNits / display_.sdrWhiteNits;
    // El contenido HDR lleva 1.0 = blanco de referencia (203 nits), que se muestra al nivel del blanco SDR.
    params.contentPeak = contentPeakNits / kSdrWhiteNits;
    params.lutScale = float(kLutSize - 1) / float(kLutSize);
    params.lutOffset = 0.5f / float(kLutSize);
    auto* context = gpu_.context();
    context->ClearState();
    context->UpdateSubresource(constants_.get(), 0, nullptr, &params, 0, 0);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(outputVs_.get(), nullptr, 0);
    context->PSSetShader(outputPs_.get(), nullptr, 0);
    ID3D11ShaderResourceView* views[2] = {scene, lutView_.get()};
    context->PSSetShaderResources(0, 2, views);
    ID3D11SamplerState* sampler = sampler_.get();
    context->PSSetSamplers(0, 1, &sampler);
    ID3D11Buffer* constants = constants_.get();
    context->PSSetConstantBuffers(0, 1, &constants);
    const D3D11_VIEWPORT viewport{0, 0, float(width), float(height), 0, 1};
    context->RSSetViewports(1, &viewport);
    context->OMSetRenderTargets(1, &output, nullptr);
    context->Draw(3, 0);
    context->ClearState();
}

void Renderer::resize(UINT width, UINT height) {
    width = std::max(1u, width);
    height = std::max(1u, height);
    if (width == width_ && height == height_)
        return;
    width_ = width;
    height_ = height;
    gpu_.dc()->SetTarget(nullptr);
    target_.reset();
    sceneBitmap_.reset();
    sceneView_.reset();
    backBufferView_.reset();
    {
        auto guard = gpu_.lock();
        gpu_.context()->ClearState();  // ninguna vista del back buffer puede seguir enlazada
        THROW_IF_FAILED(swapChain_->ResizeBuffers(0, width_, height_, DXGI_FORMAT_UNKNOWN, kSwapChainFlags));
    }
    createTarget();
}

void Renderer::setDpi(UINT dpi) {
    textFormat_.reset();
    THROW_IF_FAILED(gpu_.dwrite()->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                    DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                    15.0f * float(dpi) / 96.0f, L"es-es", textFormat_.put()));
    textFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    textFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

void Renderer::warmUp(D2D1_COLOR_F background, const std::function<bool()>& stop) {
    VISOR_TRACE_SCOPE("WarmUp");
    auto* dc = gpu_.dc();
    const auto pixelFormat = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
    const auto sourceProps = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, pixelFormat);
    const auto targetProps = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, pixelFormat);
    wil::com_ptr<ID2D1Bitmap1> source, target, converted;
    if (FAILED(dc->CreateBitmap(D2D1::SizeU(128, 128), nullptr, 0, &sourceProps, source.put())) ||
        FAILED(dc->CreateBitmap(D2D1::SizeU(64, 64), nullptr, 0, &targetProps, target.put())))
        return;
    // Pase YUV en D3D seguido de un dibujo D2D desde su salida: la primera vez cuesta ~10 ms.
    wil::com_ptr<ID3D11Texture2D> yuvOutput;
    {
        auto guard = gpu_.lock();
        yuvOutput = gpu_.yuvConverter().warmUp(gpu_.context());
    }
    if (stop())
        return;
    if (yuvOutput)
        dc->CreateBitmapFromDxgiSurface(yuvOutput.query<IDXGISurface>().get(), &sourceProps, converted.put());

    const auto dest = D2D1::RectF(0.0f, 0.0f, 64.0f, 64.0f);
    dc->SetTarget(target.get());
    dc->BeginDraw();
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    // Los mismos caminos que usan GpuImage (copia + lineal) y render() (cada interpolación).
    dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
    dc->DrawBitmap(source.get(), &dest, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR, nullptr, nullptr);
    if (converted)
        dc->DrawBitmap(converted.get(), &dest, 1.0f, D2D1_INTERPOLATION_MODE_LINEAR, nullptr, nullptr);
    dc->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
    dc->DrawBitmap(source.get(), &dest, 1.0f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, nullptr, nullptr);
    dc->DrawBitmap(source.get(), &dest, 1.0f, D2D1_INTERPOLATION_MODE_CUBIC, nullptr, nullptr);
    dc->DrawBitmap(source.get(), &dest, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, nullptr, nullptr);
    dc->EndDraw();
    dc->SetTarget(nullptr);
    if (stop())
        return;
    clear(background);
}

bool Renderer::clear(D2D1_COLOR_F background) {
    Scene empty;
    empty.background = background;
    return render(empty);
}

void Renderer::waitFrame() {
    if (frameReady_)
        return;
    VISOR_TRACE_SCOPE("WaitCompositor");
    const HANDLE handle = frameLatency_.get();
    // Mismo tope que en render(): con la ventana oculta el compositor no libera huecos.
    if (MsgWaitForMultipleObjectsEx(1, &handle, 100, QS_ALLINPUT, MWMO_INPUTAVAILABLE) != WAIT_OBJECT_0 + 1)
        frameReady_ = true;
}

bool Renderer::render(const Scene& scene) {
    VISOR_TRACE_SCOPE("Frame");
    using Clock = std::chrono::steady_clock;
    const auto waitStart = Clock::now();
    // Tope de espera: si el compositor no consume frames (ventana oculta), no se congela la UI.
    if (!frameReady_) {
        VISOR_TRACE_SCOPE("WaitCompositor");
        WaitForSingleObjectEx(frameLatency_.get(), 100, TRUE);
    }
    frameReady_ = false;
    const auto drawStart = Clock::now();
    lastWaitMs = std::chrono::duration<double, std::milli>(drawStart - waitStart).count();
    auto* dc = gpu_.dc();
    prepareImages(scene);
    dc->SetTarget(composited() ? sceneBitmap_.get() : target_.get());
    {
        VISOR_TRACE_SCOPE("DrawScene");
        dc->BeginDraw();
        draw(scene);
        if (FAILED(dc->EndDraw()))
            return false;
    }
    const auto presentStart = Clock::now();
    HRESULT hr;
    {
        VISOR_TRACE_SCOPE("Present");
        // Present usa el contexto inmediato: se serializa con los Map del hilo de carga.
        auto guard = gpu_.lock();
        if (composited())
            composite(sceneView_.get(), backBufferView_.get(), width_, height_, scene.contentPeakNits);
        hr = swapChain_->Present(1, 0);
    }
    lastDrawMs = std::chrono::duration<double, std::milli>(presentStart - drawStart).count();
    lastPresentMs = std::chrono::duration<double, std::milli>(Clock::now() - presentStart).count();
    return hr != DXGI_ERROR_DEVICE_REMOVED && hr != DXGI_ERROR_DEVICE_RESET;
}

bool Renderer::renderToFile(const Scene& scene, const std::wstring& path) {
    lastDumpError.clear();
    const auto failed = [&](std::string_view step, HRESULT hr) {
        if (SUCCEEDED(hr))
            return false;
        lastDumpError = std::format("{} 0x{:08X}", step, uint32_t(hr));
        return true;
    };
    auto* dc = gpu_.dc();
    const DXGI_FORMAT outputFormat = hdrOutput_ ? kHdrFormat : kSdrFormat;
    // Lo que D2D dibuja: directamente el resultado, o la escena que luego pasa por el pase final.
    const auto sceneTexture = createTexture(width_, height_, outputFormat, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    wil::com_ptr<ID2D1Bitmap1> target;
    const auto targetProps =
        D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, D2D1::PixelFormat(outputFormat, D2D1_ALPHA_MODE_PREMULTIPLIED));
    if (failed("CreateBitmap", dc->CreateBitmapFromDxgiSurface(sceneTexture.query<IDXGISurface>().get(), &targetProps,
                                                                target.put())))
        return false;
    prepareImages(scene);
    dc->SetTarget(target.get());
    dc->BeginDraw();
    draw(scene);
    const HRESULT drawn = dc->EndDraw();
    dc->SetTarget(nullptr);
    if (failed("EndDraw", drawn))
        return false;

    D3D11_TEXTURE2D_DESC desc{};
    sceneTexture->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    wil::com_ptr<ID3D11Texture2D> readback;
    if (failed("CreateTexture2D", gpu_.d3d()->CreateTexture2D(&desc, nullptr, readback.put())))
        return false;
    std::vector<uint8_t> pixels(size_t(width_) * height_ * 4);
    lastDumpPeakNits = 0;
    {
        auto guard = gpu_.lock();
        auto* context = gpu_.context();
        if (composited()) {
            const auto output = createTexture(width_, height_, outputFormat, D3D11_BIND_RENDER_TARGET);
            wil::com_ptr<ID3D11ShaderResourceView> sceneView;
            wil::com_ptr<ID3D11RenderTargetView> outputView;
            THROW_IF_FAILED(gpu_.d3d()->CreateShaderResourceView(sceneTexture.get(), nullptr, sceneView.put()));
            THROW_IF_FAILED(gpu_.d3d()->CreateRenderTargetView(output.get(), nullptr, outputView.put()));
            composite(sceneView.get(), outputView.get(), width_, height_, scene.contentPeakNits);
            context->CopyResource(readback.get(), output.get());
        } else {
            context->CopyResource(readback.get(), sceneTexture.get());
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (failed("Map", context->Map(readback.get(), 0, D3D11_MAP_READ, 0, &mapped)))
            return false;
        for (UINT y = 0; y < height_; ++y) {
            const auto* row = static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch;
            uint8_t* out = pixels.data() + size_t(y) * width_ * 4;
            if (!hdrOutput_) {
                std::memcpy(out, row, size_t(width_) * 4);
                continue;
            }
            // scRGB → vista SDR: el blanco SDR a 1.0, lo que pasa de ahí se recorta (solo para el PNG).
            const float toSdr = kScRgbWhiteNits / display_.sdrWhiteNits;
            const auto* half = reinterpret_cast<const DirectX::PackedVector::HALF*>(row);
            for (UINT x = 0; x < width_; ++x) {
                float c[4];
                for (int i = 0; i < 4; ++i)
                    c[i] = DirectX::PackedVector::XMConvertHalfToFloat(half[x * 4 + i]);
                const float alpha = std::clamp(c[3], 0.0f, 1.0f);
                for (int i = 0; i < 3; ++i) {
                    if (c[3] > 0)
                        lastDumpPeakNits = std::max(lastDumpPeakNits, c[i] / c[3] * kScRgbWhiteNits);
                    const float linear = alpha > 0 ? std::clamp(c[i] / alpha * toSdr, 0.0f, 1.0f) : 0.0f;
                    out[x * 4 + 2 - i] = uint8_t(std::lround(EncodeExtendedSrgb(linear) * alpha * 255));
                }
                out[x * 4 + 3] = uint8_t(std::lround(alpha * 255));
            }
        }
        context->Unmap(readback.get(), 0);
    }
    const UINT pitch = width_ * 4;
    auto factory = wil::CoCreateInstanceNoThrow<IWICImagingFactory>(CLSID_WICImagingFactory);
    wil::com_ptr<IWICStream> stream;
    wil::com_ptr<IWICBitmapEncoder> encoder;
    wil::com_ptr<IWICBitmapFrameEncode> frame;
    WICPixelFormatGUID pixelFormat = GUID_WICPixelFormat32bppPBGRA;
    return factory && !failed("CreateStream", factory->CreateStream(stream.put())) &&
           !failed("Open", stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
           !failed("Encoder", factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.put())) &&
           !failed("Encoder", encoder->Initialize(stream.get(), WICBitmapEncoderNoCache)) &&
           !failed("Frame", encoder->CreateNewFrame(frame.put(), nullptr)) && !failed("Frame", frame->Initialize(nullptr)) &&
           !failed("Frame", frame->SetSize(width_, height_)) && !failed("Frame", frame->SetPixelFormat(&pixelFormat)) &&
           !failed("Write", frame->WritePixels(height_, pitch, pitch * height_, pixels.data())) &&
           !failed("Commit", frame->Commit()) && !failed("Commit", encoder->Commit());
}

void Renderer::prepareImages(const Scene& scene) {
    if (scene.image)
        scene.image->prepare(gpu_, scene.zoom);
    if (scene.fadeFrom)
        scene.fadeFrom->prepare(gpu_, scene.fadeZoom);
    if (scene.detail)
        scene.detail->image->prepare(gpu_, scene.zoom / scene.detail->zoom);
    if (scene.fadeDetail)
        scene.fadeDetail->image->prepare(gpu_, scene.fadeZoom / scene.fadeDetail->zoom);
}

void Renderer::draw(const Scene& scene) {
    tilesPending_ = false;
    auto* dc = gpu_.dc();
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    dc->Clear(scene.background);

    // Reducción: cúbica de alta calidad sobre el mip más cercano (residuo <= 2x).
    // Ampliación: cúbica hasta 400 %, luego píxeles nítidos (que en una vectorial no significan nada).
    const auto modeFor = [](const GpuImage* image, float zoom) {
        if (image->info().vector)
            return zoom < image->pixelRatio() ? D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC : D2D1_INTERPOLATION_MODE_CUBIC;
        return zoom < 1.0f   ? D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC
               : zoom < 4.0f ? D2D1_INTERPOLATION_MODE_CUBIC
                             : D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR;
    };
    const auto bounds = [](const GpuImage* image) {
        return D2D1::RectF(0.0f, 0.0f, float(image->width()), float(image->height()));
    };
    // La imagen con su detalle, si lo tiene. Puede haber transparencia, así que donde está el detalle no se dibuja la
    // imagen: solo las franjas que lo rodean.
    const auto drawImage = [&](const GpuImage* image, size_t frame, const Detail* detail, float zoom, float opacity) {
        const auto whole = bounds(image);
        if (scene.light ? image->info().paperOnLight : image->info().paperOnDark) {
            wil::com_ptr<ID2D1SolidColorBrush> paper;
            if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(scene.light ? 0x202020 : 0xFFFFFF, opacity), paper.put())))
                dc->FillRectangle(whole, paper.get());
        }
        ID2D1Bitmap1* bitmap = image->levelFor(zoom, frame);
        const auto mode = modeFor(image, zoom);
        if (!detail) {
            dc->DrawBitmap(bitmap, &whole, opacity, mode, nullptr, nullptr);
            return;
        }
        const D2D1_RECT_F& d = detail->rect;
        const auto size = bitmap->GetSize();
        const float sx = size.width / whole.right, sy = size.height / whole.bottom;
        dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);  // las franjas encajan sin líneas entre ellas
        const float top = std::clamp(d.top, 0.0f, whole.bottom), bottom = std::clamp(d.bottom, 0.0f, whole.bottom);
        for (const auto& strip : {D2D1::RectF(0, 0, whole.right, top), D2D1::RectF(0, bottom, whole.right, whole.bottom),
                                  D2D1::RectF(0, top, d.left, bottom), D2D1::RectF(d.right, top, whole.right, bottom)}) {
            if (strip.right <= strip.left || strip.bottom <= strip.top)
                continue;
            const auto source = D2D1::RectF(strip.left * sx, strip.top * sy, strip.right * sx, strip.bottom * sy);
            dc->DrawBitmap(bitmap, &strip, opacity, mode, &source, nullptr);
        }
        const float scale = zoom / detail->zoom;
        dc->DrawBitmap(detail->image->levelFor(scale), &d, opacity, modeFor(detail->image.get(), scale), nullptr, nullptr);
        dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    };
    const bool clipped = (scene.top > 0 || scene.bottom > 0 || scene.right > 0) && (scene.image || scene.fadeFrom);
    if (clipped)  // las barras superior e inferior y el panel de información quedan libres (Mica)
        dc->PushAxisAlignedClip(D2D1::RectF(0, scene.top, scene.right > 0 ? scene.right : float(width_),
                                            float(height_) - scene.bottom),
                                D2D1_ANTIALIAS_MODE_ALIASED);

    const bool fading = scene.fadeFrom && scene.image && scene.fade < 1.0f;
    if (fading) {
        // La anterior se desvanece fuera de la nueva y sigue opaca bajo ella, para que el fundido no
        // deje ver el fondo a medio camino.
        dc->SetTransform(scene.fadeTransform);
        drawImage(scene.fadeFrom, scene.fadeFrame, scene.fadeDetail, scene.fadeZoom, 1.0f - scene.fade);
        const auto m = *D2D1::Matrix3x2F::ReinterpretBaseType(&scene.transform);
        const auto newDest = bounds(scene.image);
        float x0 = INFINITY, y0 = INFINITY, x1 = -INFINITY, y1 = -INFINITY;
        for (const auto corner : {D2D1::Point2F(0, 0), D2D1::Point2F(newDest.right, 0), D2D1::Point2F(0, newDest.bottom),
                                  D2D1::Point2F(newDest.right, newDest.bottom)}) {
            const auto p = m.TransformPoint(corner);
            x0 = std::min(x0, p.x), x1 = std::max(x1, p.x), y0 = std::min(y0, p.y), y1 = std::max(y1, p.y);
        }
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        dc->PushAxisAlignedClip(D2D1::RectF(x0, y0, x1, y1), D2D1_ANTIALIAS_MODE_ALIASED);
        dc->SetTransform(scene.fadeTransform);
        drawImage(scene.fadeFrom, scene.fadeFrame, scene.fadeDetail, scene.fadeZoom, 1.0f);
        dc->PopAxisAlignedClip();
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                             D2D1::IdentityMatrix(), scene.fade),
                      nullptr);
    }

    if (scene.image) {
        dc->SetTransform(scene.transform);
        drawImage(scene.image, scene.frame, scene.detail, scene.zoom, 1.0f);
        // Imagen teselada: sobre la vista general, los tiles del nivel que toca. Se suben pocos por
        // fotograma para no dar tirones; los que faltan llegan en los siguientes.
        if (scene.image->tiled()) {
            int budget = scene.allTiles ? INT_MAX : kTileUploadsPerFrame;
            tilesPending_ = !scene.image->drawTiles(dc, scene.transform, D2D1::SizeF(float(width_), float(height_)),
                                                    scene.zoom, modeFor(scene.image, scene.zoom), budget);
        }
    }
    if (fading) {
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        dc->PopLayer();
    }
    if (clipped) {
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        dc->PopAxisAlignedClip();
    }

    if (!scene.message.empty()) {
        textBrush_->SetColor(scene.light ? D2D1::ColorF(0x000000, 0.75f) : D2D1::ColorF(0xFFFFFF, 0.75f));
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        dc->DrawText(scene.message.data(), UINT32(scene.message.size()), textFormat_.get(),
                     D2D1::RectF(0.0f, scene.top, scene.right > 0 ? scene.right : float(width_), float(height_) - scene.bottom),
                     textBrush_.get());
    }

    if (scene.overlay && scene.overlayModel)
        scene.overlay->draw(dc, gpu_.dwrite(), *scene.overlayModel, scene.now);
}
