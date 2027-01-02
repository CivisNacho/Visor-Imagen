#pragma once

#include "app/FrameTimer.h"
#include "app/Resident.h"
#include "app/Window.h"
#include "pipeline/DecodeScheduler.h"
#include "pipeline/FolderModel.h"
#include "pipeline/ImageCache.h"
#include "render/GpuDevice.h"
#include "render/GpuImage.h"
#include "render/Renderer.h"
#include "ui/Overlay.h"
#include "update/Updater.h"
#include "view/ViewState.h"

#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

class App {
public:
    // Tamaño y fecha de escritura al decodificar: si cambian en disco, se vuelve a cargar.
    struct FileStamp {
        uint64_t size = 0, written = 0;
        bool operator==(const FileStamp&) const = default;
    };

    // --resident-exit: el residente termina (o, si muestra una imagen, deja de serlo y termina al cerrarla).
    static constexpr UINT kResidentExitMessage = WM_APP + 5;

    int run(HINSTANCE instance, int showCommand, std::span<const std::wstring> args);
    LRESULT handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

private:
    void createGraphics(GpuDevice::D3D d3d = {});
    void onDeviceLost();
    void openFile(const std::wstring& path);
    // Residente: se oculta y suelta todo lo de la imagen, o sale de segundo plano para mostrar otra.
    void enterBackground();
    void leaveBackground();
    void trimBackground();
    void prewarmIsolation();
    void openDialog();
    void navigate(int delta);
    void navigateTo(size_t index);
    void navigateToEnd(bool last);
    // Muestra lo mejor que haya en caché para la imagen actual y reprograma los trabajos.
    void showCurrent();
    void placeWindow(float imageW, float imageH);
    void fitSize(const RECT& work, float imageW, float imageH, int& w, int& h) const;
    void resizeWindowToImage();
    bool stepWindowAnimation(double now);
    void finishWindowAnimation();
    void toggleInfo();
    void applyClientSize();
    struct WindowAnim {
        RECT from{}, to{};
        double start = 0;
        bool active = false;
    } windowAnim_;
    void scheduleJobs();
    void onDecoded();
    void onFolderChanged();
    void onFolderListed();
    void showFolderCurrent();
    void render();
    // Pide un fotograma para cuando la cola de mensajes se vacíe (ver App.cpp).
    void invalidate();
    // Recalcula lo que muestra la interfaz y avanza sus fundidos.
    void prepareOverlay(double now);
    void buildInfo();
    void performAction(const Overlay::Hit& hit);
    void deleteCurrent();
    void onUpdateChanged();
    void dragZoomSlider(float x);
    std::wstring describe(bool details = true, bool view = true) const;  // «JPEG · 3840×2400 · 3/15 · 40 %»
    Scene makeScene(double now) const;
    std::optional<VectorRegion> missingDetail() const;
    void dropFade();
    void syncAnimation();
    void onAnimationTick();
    void askNextFrame();
    void showNextFrame();
    void clickImage(POINT p);
    D2D1_COLOR_F background() const;
    void applyTheme();  // modo claro u oscuro y color de énfasis de Windows
    void viewChanged(bool now = false);
    // Vuelve a consultar la pantalla (HDR, blanco SDR, perfil ICC) y adapta la salida si cambió.
    void refreshDisplay();
    DisplayInfo queryDisplay() const;
    // Scheduler a la espera de un dispositivo nuevo (que createGraphics entrega).
    void startScheduler();
    // Barra de título y zona de la imagen bajo ella (al cambiar tamaño, DPI o pantalla completa).
    void updateLayout(bool window = true);
    bool fading(double now) const;
    void updateTitle();
    void benchStep();
    void imageChosen();
    bool animating() const;
    void scheduleRelease();
    void releaseMemory(bool now = false);
    bool previewSuffices(const GpuImage& preview) const;
    bool displaySettled() const;
    // Además, si es vectorial, nítida al zoom actual y sin moverse (pruebas).
    bool displaySharp() const { return displaySettled() && !playback_ && !missingDetail(); }
    SIZE screenSize() const;
    std::string memoryReport() const;

    Window window_;
    std::unique_ptr<GpuDevice> gpu_;
    std::promise<const GpuDevice*> gpuPromise_;
    std::unique_ptr<Renderer> renderer_;
    std::unique_ptr<ImageCache> cache_;
    FolderModel folder_;
    ViewState view_;

    std::wstring currentPath_;                             // imagen pedida
    std::shared_ptr<GpuImage> displayed_;                  // imagen en pantalla (puede ser la anterior)
    std::wstring displayedPath_;
    bool displayedIsPreview_ = false;
    Detail detail_;                                        // vectorial: la zona visible, a la escala a la que se ve
    VectorRegion detailRegion_;                            // la que se pidió para detail_
    bool detailRequested_ = false;                         // hay otra en camino
    // Vectorial animada: cada fotograma es un detalle dibujado para el instante en el que se va a ver.
    struct Playback {
        FrameTimer::Clock::time_point start;  // el segundo cero de la animación
        FrameTimer::Clock::time_point asked;  // cuándo se pidió el próximo
        std::optional<double> wanted;  // momento del próximo, mientras se dibuja
        Detail next;                   // ya dibujado: espera su hora
        VectorRegion nextRegion;
        bool ends = false;             // es el último
        double cost = 0;               // segundos que tarda un fotograma
        double period = 0;             // entre dos refrescos de la pantalla
    };
    std::optional<Playback> playback_;                     // vacío: parada
    std::vector<VectorRegion::Click> clicks_;              // los hechos en ella
    double playTime_ = 0;                                  // momento de la animación que hay en pantalla
    bool playEnded_ = false;
    size_t frame_ = 0;                                     // fotograma en pantalla (animaciones)
    std::optional<FrameTimer> frameTimer_;
    std::optional<FrameTimer::Clock::time_point> frameDue_;  // cuándo toca el siguiente; vacío: sin animación en marcha
    std::wstring viewPath_;                                // imagen para la que se ajustó view_
    std::unordered_map<std::wstring, std::wstring> errors_;  // ruta → error, para no reintentar
    std::unordered_set<std::wstring> noPreview_;              // vista previa innecesaria o fallida
    std::unordered_set<std::wstring> noDetail_;                // vectoriales que no se han podido dibujar ampliadas
    std::unordered_set<std::wstring> tooBigToPrefetch_;       // gigantes: sin precarga
    std::wstring message_;
    int direction_ = 1;
    ptrdiff_t pendingSteps_ = 0;  // navegación pedida antes de conocer la carpeta

    // Fundido breve al pasar de una imagen a otra: la anterior, tal como se veía, debajo.
    std::shared_ptr<GpuImage> fadeFrom_;
    Detail fadeDetail_;
    D2D1_MATRIX_3X2_F fadeTransform_{};
    float fadeZoom_ = 1;
    size_t fadeFrame_ = 0;
    double fadeStart_ = 0;
    float contentTop_ = 0, contentBottom_ = 0, layoutWidth_ = -1, layoutHeight_ = -1;  // última disposición aplicada

    // Pantalla: la real o, en pruebas, la forzada con --hdr / --icc.
    DisplayInfo display_;
    std::optional<DisplayInfo> forcedDisplay_;

    // Interfaz.
    Overlay overlay_;
    OverlayModel overlayModel_;
    bool overlayAnimating_ = false;
    bool dirty_ = false;       // fotograma pedido con invalidate()
    bool modal_ = false;       // dentro del bucle modal de Windows (mover/redimensionar, menú del sistema)
    int dialogs_ = 0;          // diálogos abiertos (abrir, papelera): también llevan su propio bucle
    std::wstring windowTitle_;  // último título puesto a la ventana
    std::wstring infoPath_;  // imagen para la que se calculó el panel de información
    InfoModel info_;
    std::unordered_map<std::wstring, FileStamp> stamps_;

    bool dragging_ = false;
    std::optional<POINT> pressed_;  // dónde se pulsó el botón, mientras pueda ser un clic y no un arrastre
    bool sliderDragging_ = false;
    bool trackingMouse_ = false;
    POINT lastMouse_{};
    int deviceResets_ = 0;

    bool resident_ = false;    // --resident: al cerrar la ventana se oculta en vez de terminar
    bool background_ = false;  // residente oculto, a la espera de una imagen
    ResidentRequest request_;  // la última recibida

    Updater updater_;
    Updater::Status update_;    // lo que muestra la interfaz
    bool updateAsked_ = false;  // ya se miró si tocaba buscar actualizaciones desde que se abrió la ventana
    bool canUpdate_ = false, autoUpdate_ = false;

    bool showUi_ = false, showInfo_ = false, showHelp_ = false;  // pruebas con --dump
    bool bench_ = false;
    bool dedicatedGpu_ = false;  // --gpu dedicated: la GPU de alto rendimiento en equipos con dos
    std::wstring dumpPath_;
    float dumpZoom_ = 0;
    bool dumpProgressive_ = false;
    int uiFrames_ = 0;  // --ui-frames N
    double playSeconds_ = 0;  // --play S
    std::vector<VectorRegion::Click> dumpClicks_;  // --click S,X,Y
    std::vector<double> playShown_;  // --play: cuándo salió cada fotograma y a qué momento corresponde, en segundos
    bool dumpFullscreen_ = false;      // --show-fullscreen
    std::optional<bool> forcedLight_;  // --theme light|dark
    bool themeSwitch_ = false;         // --theme-switch
    bool light_ = false;               // tema claro
    std::optional<POINT> dumpHover_;   // --hover X Y
    SIZE dumpSize_{};                  // --window-size ancho alto
    std::wstring dumpToast_;           // --toast texto
    int progressiveFrames_ = 0;
    std::chrono::steady_clock::time_point progressiveStart_;
    int benchPhase_ = 0;
    bool cacheIdle_ = false;       // caché vaciada tras kIdleCacheMs en la misma imagen: sin precarga
    bool releasePending_ = false;  // memoria por liberar en cuanto el visor no tenga nada que hacer
    bool navigationHeld_ = false;  // tecla de navegación pulsada (WM_KEYDOWN … WM_KEYUP): no se libera memoria
    std::vector<std::wstring> prefetch_;  // vecinas pedidas en la última planificación (--bench espera a que lleguen)
    int burstLeft_ = 0;
    UINT burstMs_ = 33;
    int burstReturn_ = 0;
    bool benchSettle_ = false;
    int burstMisses_ = 0;
    std::chrono::steady_clock::time_point burstStart_;
    double benchPreviewMs_ = -1;
    double benchFullMs_ = -1;
    double benchProcessMs_ = -1;
    std::string benchDetail_;
    std::string benchStartup_;  // fases del arranque (ms desde que se creó el proceso)
    int exitCode_ = 0;
    std::chrono::steady_clock::time_point openStart_;

    // Último miembro: sus hilos se detienen antes de destruir la caché y el dispositivo GPU.
    std::unique_ptr<DecodeScheduler> scheduler_;
};
