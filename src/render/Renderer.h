#pragma once

#include "render/Display.h"
#include "render/GpuDevice.h"

#include <wil/resource.h>

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <string_view>

class GpuImage;
class Overlay;
struct OverlayModel;

// Zona de una imagen vectorial dibujada a la escala exacta a la que se ve: sustituye a esa parte de la imagen.
struct Detail {
    std::shared_ptr<GpuImage> image;
    D2D1_RECT_F rect{};  // en coordenadas de la imagen
    float zoom = 0;      // píxeles por píxel lógico
};

struct Scene {
    const GpuImage* image = nullptr;
    size_t frame = 0;
    D2D1_MATRIX_3X2_F transform = D2D1::Matrix3x2F::Identity();
    float zoom = 1.0f;
    const Detail* detail = nullptr;
    D2D1_COLOR_F background{};
    bool light = false;     // tema claro: color del mensaje y de la hoja bajo los dibujos que no se verían
    std::wstring_view message;
    float top = 0;          // la imagen se dibuja por debajo de esta y (barra de título)
    float bottom = 0;       // … y por encima de height - bottom (barra inferior)
    float right = 0;        // … y a la izquierda de esta x (panel de información); 0 = todo el ancho
    // Fundido: la imagen anterior debajo, opaca, y la nueva encima con opacidad `fade` (< 1).
    const GpuImage* fadeFrom = nullptr;
    size_t fadeFrame = 0;
    D2D1_MATRIX_3X2_F fadeTransform = D2D1::Matrix3x2F::Identity();
    float fadeZoom = 1.0f;
    const Detail* fadeDetail = nullptr;
    float fade = 1.0f;
    // Pico (nits) del contenido HDR en pantalla en float 16; 0 si no hay. Para ajustarlo a la pantalla.
    float contentPeakNits = 0;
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
    UINT width() const { return width_; }
    UINT height() const { return height_; }
    void setDpi(UINT dpi);
    // Pantalla en la que está la ventana: HDR (swap chain scRGB en float 16) o SDR, con o sin perfil ICC.
    void setDisplay(const DisplayInfo& display);
    bool hdrOutput() const { return hdrOutput_; }
    bool colorManaged() const { return lutView_ != nullptr; }
    // Devuelve false si hay que recrear el dispositivo.
    bool render(const Scene& scene);
    // Espera al hueco del compositor para el próximo fotograma sin dejar de atender a la cola de mensajes del
    // hilo: vuelve en cuanto hay hueco (frameReady() pasa a true y render() ya no espera) o llega un mensaje.
    void waitFrame();
    bool frameReady() const { return frameReady_; }
    // Compila por adelantado los shaders de D2D del primer frame y presenta el fondo.
    // Se llama mientras el primer archivo se decodifica, con el hilo de UI ocioso.
    void warmUp(D2D1_COLOR_F background, const std::function<bool()>& stop);
    // Presenta solo el fondo: la próxima vez que se muestre la ventana no aparece la imagen anterior.
    bool clear(D2D1_COLOR_F background);
    // Dibuja la escena fuera de pantalla y la guarda como PNG (modo --bench --dump, para pruebas).
    // En HDR, el PNG es la salida scRGB vista en SDR (recortada en el blanco SDR) y lastDumpPeakNits
    // dice la luminancia máxima que se habría enviado a la pantalla.
    bool renderToFile(const Scene& scene, const std::wstring& path);
    float lastDumpPeakNits = 0;
    std::string lastDumpError;  // paso y HRESULT del fallo, para el informe de --bench
    // El último fotograma dejó tiles sin subir: hay que dibujar otro.
    bool tilesPending() const { return tilesPending_; }

    // Tiempos del último frame (modo --bench).
    double lastWaitMs = 0;
    double lastDrawMs = 0;
    double lastPresentMs = 0;

private:
    static constexpr int kTileUploadsPerFrame = 8;  // ~8 MB por fotograma

    void createTarget();
    void prepareImages(const Scene& scene);
    void draw(const Scene& scene);  // entre BeginDraw y EndDraw
    // Con salida HDR o perfil ICC la escena se dibuja en una textura intermedia y un pase final la
    // convierte al espacio de la pantalla.
    bool composited() const { return hdrOutput_ || lutView_; }
    wil::com_ptr<ID3D11Texture2D> createTexture(UINT width, UINT height, DXGI_FORMAT format, UINT bind) const;
    // Pase final (con el lock de GPU tomado).
    void composite(ID3D11ShaderResourceView* scene, ID3D11RenderTargetView* output, UINT width, UINT height,
                   float contentPeakNits) const;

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
    bool frameReady_ = false;  // el hueco del compositor ya se esperó (waitFrame)

    DisplayInfo display_;
    bool hdrOutput_ = false;
    // Modo compuesto: la escena en una textura intermedia (float 16 en HDR) y el back buffer como destino D3D.
    wil::com_ptr<ID2D1Bitmap1> sceneBitmap_;
    wil::com_ptr<ID3D11ShaderResourceView> sceneView_;
    wil::com_ptr<ID3D11RenderTargetView> backBufferView_;
    wil::com_ptr<ID3D11ShaderResourceView> lutView_;
    wil::com_ptr<ID3D11VertexShader> outputVs_;
    wil::com_ptr<ID3D11PixelShader> outputPs_;
    wil::com_ptr<ID3D11SamplerState> sampler_;
    wil::com_ptr<ID3D11Buffer> constants_;
};
