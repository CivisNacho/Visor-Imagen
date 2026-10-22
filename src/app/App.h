#pragma once

#include "app/Window.h"
#include "pipeline/DecodeScheduler.h"
#include "pipeline/FolderModel.h"
#include "pipeline/ImageCache.h"
#include "render/GpuDevice.h"
#include "render/GpuImage.h"
#include "render/Renderer.h"
#include "ui/Overlay.h"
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

    int run(HINSTANCE instance, int showCommand, std::span<const std::wstring> args);
    LRESULT handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

private:
    void createGraphics(GpuDevice::D3D d3d = {});
    void onDeviceLost();
    void openFile(const std::wstring& path);
    void prewarmIsolation();
    void openDialog();
    void navigate(int delta);
    void navigateTo(size_t index);
    // Muestra lo mejor que haya en caché para la imagen actual y reprograma los trabajos.
    void showCurrent();
    void scheduleJobs();
    void onDecoded();
    void onFolderChanged();
    void render();
    // Recalcula lo que muestra la interfaz y avanza sus fundidos.
    void prepareOverlay(double now);
    void buildInfo();
    void performAction(const Overlay::Hit& hit);
    void deleteCurrent();
    std::wstring describe() const;  // «JPEG · 3840×2400 · 3/15 · 40 %»
    bool stripReady() const;
    Scene makeScene(double now) const;
    void syncAnimation();
    D2D1_COLOR_F background() const;
    void viewChanged();
    // Vuelve a consultar la pantalla (HDR, blanco SDR, perfil ICC) y adapta la salida si cambió.
    void refreshDisplay();
    DisplayInfo queryDisplay() const;
    // Scheduler a la espera de un dispositivo nuevo (que createGraphics entrega).
    void startScheduler();
    // Barra de título y zona de la imagen bajo ella (al cambiar tamaño, DPI o pantalla completa).
    void updateLayout();
    bool fading(double now) const;
    void updateTitle();
    void benchStep();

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
    size_t frame_ = 0;                                     // fotograma en pantalla (animaciones)
    std::wstring viewPath_;                                // imagen para la que se ajustó view_
    std::unordered_map<std::wstring, std::wstring> errors_;  // ruta → error, para no reintentar
    std::unordered_set<std::wstring> noPreview_;              // vista previa innecesaria o fallida
    std::unordered_set<std::wstring> tooBigToPrefetch_;       // gigantes: sin precarga
    std::wstring message_;
    int direction_ = 1;

    // Fundido breve al pasar de una imagen a otra: la anterior, tal como se veía, debajo.
    std::shared_ptr<GpuImage> fadeFrom_;
    D2D1_MATRIX_3X2_F fadeTransform_{};
    float fadeZoom_ = 1;
    size_t fadeFrame_ = 0;
    double fadeStart_ = 0;
    float contentTop_ = 0, layoutWidth_ = -1, layoutHeight_ = -1;  // última disposición aplicada

    // Pantalla: la real o, en pruebas, la forzada con --hdr / --icc.
    DisplayInfo display_;
    std::optional<DisplayInfo> forcedDisplay_;

    // Interfaz.
    Overlay overlay_;
    OverlayModel overlayModel_;
    bool overlayAnimating_ = false;
    std::unordered_map<std::wstring, std::shared_ptr<GpuImage>> thumbs_;  // miniaturas de la tira
    std::unordered_set<std::wstring> noThumb_;
    std::wstring infoPath_;  // imagen para la que se calculó el panel de información
    std::vector<std::pair<std::wstring, std::wstring>> infoRows_;
    std::unordered_map<std::wstring, FileStamp> stamps_;

    bool dragging_ = false;
    bool trackingMouse_ = false;
    POINT lastMouse_{};
    int deviceResets_ = 0;

    bool newWindow_ = false;  // --new-window: no reutilizar una ventana ya abierta
    bool showUi_ = false, showInfo_ = false, showHelp_ = false;  // pruebas con --dump
    bool bench_ = false;
    std::wstring dumpPath_;
    float dumpZoom_ = 0;
    bool dumpProgressive_ = false;
    int progressiveFrames_ = 0;
    std::chrono::steady_clock::time_point progressiveStart_;
    int benchPhase_ = 0;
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
