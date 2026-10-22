#pragma once

#include "app/Window.h"
#include "decode/Decoder.h"
#include "render/GpuDevice.h"
#include "render/GpuImage.h"
#include "render/Renderer.h"
#include "view/ViewState.h"

#include <chrono>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>

struct LoadResult {
    uint64_t generation = 0;
    ImageInfo info;
    StagingImage staging;
    std::wstring error;
    double decodeMs = 0;  // incluye mapMs
    double mapMs = 0;
};

class App {
public:
    int run(HINSTANCE instance, int showCommand, std::span<const std::wstring> args);
    LRESULT handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

private:
    void createGraphics();
    void onDeviceLost();
    void open(const std::wstring& path);
    void openDialog();
    void cancelLoad();
    void onLoaded();
    void render();
    void viewChanged();
    void updateTitle();

    Window window_;
    std::unique_ptr<GpuDevice> gpu_;
    std::unique_ptr<Renderer> renderer_;
    std::unique_ptr<GpuImage> image_;
    ViewState view_;
    ImageInfo info_;
    std::wstring path_;
    std::wstring message_;

    bool dragging_ = false;
    POINT lastMouse_{};
    int deviceResets_ = 0;

    bool bench_ = false;
    int benchRuns_ = 0;
    int exitCode_ = 0;
    std::chrono::steady_clock::time_point openStart_;

    uint64_t generation_ = 0;
    std::mutex pendingMutex_;
    std::unique_ptr<LoadResult> pending_;
    // Último miembro: se detiene y se une antes de destruir el dispositivo GPU.
    std::jthread loader_;
};
