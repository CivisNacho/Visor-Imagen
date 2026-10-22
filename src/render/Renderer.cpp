#include "render/Renderer.h"

#include "render/GpuImage.h"
#include "render/YuvConverter.h"
#include "ui/Overlay.h"

#include <dxgi1_3.h>
#include <wincodec.h>
#include <wil/resource.h>
#include <wil/result.h>

#include <algorithm>
#include <chrono>
#include <climits>

namespace {
constexpr UINT kSwapChainFlags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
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

    THROW_IF_FAILED(gpu_.dc()->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.75f), textBrush_.put()));
    createTarget();
    setDpi(96);
}

Renderer::~Renderer() {
    gpu_.dc()->SetTarget(nullptr);
}

void Renderer::createTarget() {
    wil::com_ptr<IDXGISurface> surface;
    THROW_IF_FAILED(swapChain_->GetBuffer(0, IID_PPV_ARGS(surface.put())));
    const auto props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    THROW_IF_FAILED(gpu_.dc()->CreateBitmapFromDxgiSurface(surface.get(), &props, target_.put()));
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
    THROW_IF_FAILED(swapChain_->ResizeBuffers(0, width_, height_, DXGI_FORMAT_UNKNOWN, kSwapChainFlags));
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

void Renderer::warmUp(D2D1_COLOR_F background) {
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

    Scene empty;
    empty.background = background;
    render(empty);
}

bool Renderer::render(const Scene& scene) {
    using Clock = std::chrono::steady_clock;
    const auto waitStart = Clock::now();
    // Tope de espera: si el compositor no consume frames (ventana oculta), no se congela la UI.
    WaitForSingleObjectEx(frameLatency_.get(), 100, TRUE);
    const auto drawStart = Clock::now();
    lastWaitMs = std::chrono::duration<double, std::milli>(drawStart - waitStart).count();
    auto* dc = gpu_.dc();
    dc->SetTarget(target_.get());
    dc->BeginDraw();
    draw(scene);
    if (FAILED(dc->EndDraw()))
        return false;
    const auto presentStart = Clock::now();
    HRESULT hr;
    {
        // Present usa el contexto inmediato: se serializa con los Map del hilo de carga.
        auto guard = gpu_.lock();
        hr = swapChain_->Present(1, 0);
    }
    lastDrawMs = std::chrono::duration<double, std::milli>(presentStart - drawStart).count();
    lastPresentMs = std::chrono::duration<double, std::milli>(Clock::now() - presentStart).count();
    return hr != DXGI_ERROR_DEVICE_REMOVED && hr != DXGI_ERROR_DEVICE_RESET;
}

bool Renderer::renderToFile(const Scene& scene, const std::wstring& path) {
    auto* dc = gpu_.dc();
    const auto format = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
    const auto size = D2D1::SizeU(width_, height_);
    wil::com_ptr<ID2D1Bitmap1> target, readback;
    const auto targetProps = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET, format);
    const auto readProps = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, format);
    if (FAILED(dc->CreateBitmap(size, nullptr, 0, &targetProps, target.put())) ||
        FAILED(dc->CreateBitmap(size, nullptr, 0, &readProps, readback.put())))
        return false;
    dc->SetTarget(target.get());
    dc->BeginDraw();
    draw(scene);
    const HRESULT drawn = dc->EndDraw();
    dc->SetTarget(nullptr);
    if (FAILED(drawn) || FAILED(readback->CopyFromBitmap(nullptr, target.get(), nullptr)))
        return false;

    D2D1_MAPPED_RECT mapped{};
    if (FAILED(readback->Map(D2D1_MAP_OPTIONS_READ, &mapped)))
        return false;
    auto unmap = wil::scope_exit([&] { readback->Unmap(); });
    auto factory = wil::CoCreateInstanceNoThrow<IWICImagingFactory>(CLSID_WICImagingFactory);
    wil::com_ptr<IWICStream> stream;
    wil::com_ptr<IWICBitmapEncoder> encoder;
    wil::com_ptr<IWICBitmapFrameEncode> frame;
    WICPixelFormatGUID pixelFormat = GUID_WICPixelFormat32bppPBGRA;
    return factory && SUCCEEDED(factory->CreateStream(stream.put())) &&
           SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
           SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.put())) &&
           SUCCEEDED(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache)) &&
           SUCCEEDED(encoder->CreateNewFrame(frame.put(), nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) &&
           SUCCEEDED(frame->SetSize(width_, height_)) && SUCCEEDED(frame->SetPixelFormat(&pixelFormat)) &&
           SUCCEEDED(frame->WritePixels(height_, mapped.pitch, mapped.pitch * height_, mapped.bits)) &&
           SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
}

void Renderer::draw(const Scene& scene) {
    tilesPending_ = false;
    auto* dc = gpu_.dc();
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    dc->Clear(scene.background);

    // Reducción: cúbica de alta calidad sobre el mip más cercano (residuo <= 2x).
    // Ampliación: cúbica hasta 400 %, luego píxeles nítidos.
    const auto modeFor = [](float zoom) {
        return zoom < 1.0f   ? D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC
               : zoom < 4.0f ? D2D1_INTERPOLATION_MODE_CUBIC
                             : D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR;
    };
    const auto bounds = [](const GpuImage* image) {
        return D2D1::RectF(0.0f, 0.0f, float(image->width()), float(image->height()));
    };
    const bool clipped = scene.top > 0 && (scene.image || scene.fadeFrom);
    if (clipped)  // la barra de título queda libre (Mica)
        dc->PushAxisAlignedClip(D2D1::RectF(0, scene.top, float(width_), float(height_)), D2D1_ANTIALIAS_MODE_ALIASED);

    const bool fading = scene.fadeFrom && scene.image && scene.fade < 1.0f;
    if (fading) {
        // La anterior se desvanece fuera de la nueva y sigue opaca bajo ella, para que el fundido no
        // deje ver el fondo a medio camino.
        const auto dest = bounds(scene.fadeFrom);
        ID2D1Bitmap1* bitmap = scene.fadeFrom->levelFor(scene.fadeZoom, scene.fadeFrame);
        const auto mode = modeFor(scene.fadeZoom);
        dc->SetTransform(scene.fadeTransform);
        dc->DrawBitmap(bitmap, &dest, 1.0f - scene.fade, mode, nullptr, nullptr);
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
        dc->DrawBitmap(bitmap, &dest, 1.0f, mode, nullptr, nullptr);
        dc->PopAxisAlignedClip();
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                             D2D1::IdentityMatrix(), scene.fade),
                      nullptr);
    }

    if (scene.image) {
        const auto mode = modeFor(scene.zoom);
        const auto dest = bounds(scene.image);
        dc->SetTransform(scene.transform);
        dc->DrawBitmap(scene.image->levelFor(scene.zoom, scene.frame), &dest, 1.0f, mode, nullptr, nullptr);
        // Imagen teselada: sobre la vista general, los tiles del nivel que toca. Se suben pocos por
        // fotograma para no dar tirones; los que faltan llegan en los siguientes.
        if (scene.image->tiled()) {
            int budget = scene.allTiles ? INT_MAX : kTileUploadsPerFrame;
            tilesPending_ = !scene.image->drawTiles(dc, scene.transform, D2D1::SizeF(float(width_), float(height_)),
                                                    scene.zoom, mode, budget);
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
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
        dc->DrawText(scene.message.data(), UINT32(scene.message.size()), textFormat_.get(),
                     D2D1::RectF(0.0f, scene.top, float(width_), float(height_)), textBrush_.get());
    }

    if (scene.overlay && scene.overlayModel)
        scene.overlay->draw(dc, gpu_.dwrite(), *scene.overlayModel, scene.now);
}
