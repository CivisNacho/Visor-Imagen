#pragma once

#include "app/Window.h"
#include "pipeline/DecodeScheduler.h"
#include "pipeline/FolderModel.h"
#include "pipeline/ImageCache.h"
#include "render/GpuDevice.h"
#include "render/GpuImage.h"
#include "render/Renderer.h"
#include "view/ViewState.h"

#include <chrono>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>

class App {
public:
    int run(HINSTANCE instance, int showCommand, std::span<const std::wstring> args);
    LRESULT handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

private:
    void createGraphics();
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
    Scene makeScene() const;
    void syncAnimation();
    D2D1_COLOR_F background() const;
    void viewChanged();
    void updateTitle();
    void benchStep();

    Window window_;
    std::unique_ptr<GpuDevice> gpu_;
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

    bool dragging_ = false;
    POINT lastMouse_{};
    int deviceResets_ = 0;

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
    int exitCode_ = 0;
    std::chrono::steady_clock::time_point openStart_;

    // Último miembro: sus hilos se detienen antes de destruir la caché y el dispositivo GPU.
    std::unique_ptr<DecodeScheduler> scheduler_;
};
