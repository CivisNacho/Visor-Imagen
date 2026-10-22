#pragma once

#include "render/GpuDevice.h"

#include <wil/resource.h>

#include <string>
#include <string_view>

class GpuImage;
class Overlay;
struct OverlayModel;

struct Scene {
    const GpuImage* image = nullptr;
    size_t frame = 0;
    D2D1_MATRIX_3X2_F transform = D2D1::Matrix3x2F::Identity();
    float zoom = 1.0f;
    D2D1_COLOR_F background{};
    std::wstring_view message;
    float top = 0;          // la imagen se dibuja por debajo de esta y (barra de título)
    // Fundido: la imagen anterior debajo, opaca, y la nueva encima con opacidad `fade` (< 1).
    const GpuImage* fadeFrom = nullptr;
    size_t fadeFrame = 0;
    D2D1_MATRIX_3X2_F fadeTransform = D2D1::Matrix3x2F::Identity();
    float fadeZoom = 1.0f;
    float fade = 1.0f;
    bool allTiles = false;  // subir todos los tiles visibles en este fotograma (volcados de prueba)
    // Interfaz encima de la imagen (opcional).
    const Overlay* overlay = nullptr;
    const OverlayModel* overlayModel = nullptr;
    double now = 0;
};

// Swap chain flip-model presentado mediante DirectComposition.
class Renderer {
public:
    Renderer(GpuDevice& gpu, HWND hwnd, UINT width, UINT height);
    ~Renderer();

    void resize(UINT width, UINT height);
    void setDpi(UINT dpi);
    // Devuelve false si hay que recrear el dispositivo.
    bool render(const Scene& scene);
    // Compila por adelantado los shaders de D2D del primer frame y presenta el fondo.
    // Se llama mientras el primer archivo se decodifica, con el hilo de UI ocioso.
    void warmUp(D2D1_COLOR_F background);
    // Dibuja la escena fuera de pantalla y la guarda como PNG (modo --bench --dump, para pruebas).
    bool renderToFile(const Scene& scene, const std::wstring& path);
    // El último fotograma dejó tiles sin subir: hay que dibujar otro.
    bool tilesPending() const { return tilesPending_; }

    // Tiempos del último frame (modo --bench).
    double lastWaitMs = 0;
    double lastDrawMs = 0;
    double lastPresentMs = 0;

private:
    static constexpr int kTileUploadsPerFrame = 8;  // ~8 MB por fotograma

    void createTarget();
    void draw(const Scene& scene);  // entre BeginDraw y EndDraw

    GpuDevice& gpu_;
    UINT width_;
    UINT height_;
    wil::com_ptr<IDXGISwapChain1> swapChain_;
    wil::unique_handle frameLatency_;
    wil::com_ptr<IDCompositionTarget> compositionTarget_;
    wil::com_ptr<IDCompositionVisual> visual_;
    wil::com_ptr<ID2D1Bitmap1> target_;
    wil::com_ptr<ID2D1SolidColorBrush> textBrush_;
    wil::com_ptr<IDWriteTextFormat> textFormat_;
    bool tilesPending_ = false;
};
