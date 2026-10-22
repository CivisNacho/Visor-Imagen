#include "app/App.h"

#include <dxgi1_4.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <wil/resource.h>
#include <wil/result.h>
#include <windowsx.h>

#include "isolation/DecodeHost.h"

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <format>

namespace {

constexpr UINT WM_APP_DECODED = WM_APP + 1;
constexpr UINT WM_APP_FOLDER_CHANGED = WM_APP + 2;
constexpr UINT_PTR kBenchTimer = 1;
constexpr UINT_PTR kAnimationTimer = 2;
constexpr wchar_t kHint[] = L"Arrastra una imagen aquí o pulsa Ctrl+O";

using Clock = std::chrono::steady_clock;

double MsSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

double MsSinceProcessStart() {
    FILETIME creation, exit, kernel, user, now;
    GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user);
    GetSystemTimePreciseAsFileTime(&now);
    const auto ticks = [](FILETIME f) { return (uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    return double(ticks(now) - ticks(creation)) / 10000.0;
}

std::wstring FileName(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

// Salida del modo --bench: stdout heredado (redirección) y depurador.
void WriteOutput(const std::string& text) {
    const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out && out != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(out, text.data(), DWORD(text.size()), &written, nullptr);
    }
    OutputDebugStringA(text.c_str());
}

// La mitad del presupuesto de memoria de vídeo que el sistema concede, entre 256 MB y 2 GB.
// En GPUs integradas (memoria unificada) la "VRAM" es RAM del sistema: máximo 1 GB.
uint64_t CacheBudget(const GpuDevice& gpu) {
    constexpr uint64_t kMin = 256ull << 20;
    D3D11_FEATURE_DATA_D3D11_OPTIONS2 options{};
    const bool unified = SUCCEEDED(gpu.d3d()->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS2, &options,
                                                                  sizeof(options))) &&
                         options.UnifiedMemoryArchitecture;
    const uint64_t kMax = (unified ? 1024ull : 2048ull) << 20;
    wil::com_ptr<IDXGIAdapter> adapter;
    DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
    if (FAILED(gpu.dxgi()->GetAdapter(adapter.put())))
        return kMin;
    const auto adapter3 = adapter.try_query<IDXGIAdapter3>();
    if (!adapter3 || FAILED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory)))
        return kMin;
    return std::clamp(memory.Budget / 2, kMin, kMax);
}

}  // namespace

int App::run(HINSTANCE instance, int showCommand, std::span<const std::wstring> args) {
    std::wstring file;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == L"--bench")
            bench_ = true;
        else if (args[i] == L"--dump" && i + 1 < args.size()) {
            bench_ = true;
            dumpPath_ = args[++i];
        } else if (args[i] == L"--zoom" && i + 1 < args.size()) {
            dumpZoom_ = std::wcstof(args[++i].c_str(), nullptr);  // --dump con un zoom centrado concreto
        } else if (args[i] == L"--progressive") {
            dumpProgressive_ = true;  // --dump tras subir los tiles por el bucle normal (8 por fotograma)
        } else
            file = args[i];
    }

    window_.create(instance, this);
    // Las pruebas automáticas no roban el foco; con --dump la ventana queda fuera de la pantalla.
    if (!dumpPath_.empty())
        SetWindowPos(window_.hwnd(), nullptr, -20000, -20000, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    createGraphics();
    ShowWindow(window_.hwnd(), bench_ ? SW_SHOWNOACTIVATE : showCommand);

    if (!file.empty())
        openFile(file);
    else
        message_ = kHint;
    if (!displayed_ && message_.empty())
        renderer_->warmUp(background());
    render();

    MSG msg;
    auto lastTick = Clock::now();
    for (;;) {
        // Mientras el zoom/paneo se anima o faltan tiles por subir se procesan mensajes sin bloquear y se
        // dibuja cada fotograma (Present espera a la tasa de refresco); en reposo se duerme en GetMessage.
        const bool animating = view_.animating() || (renderer_ && renderer_->tilesPending());
        if (animating ? !PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE) : !GetMessageW(&msg, nullptr, 0, 0)) {
            if (!animating)
                break;
            const auto now = Clock::now();
            const float dt = std::chrono::duration<float>(now - lastTick).count();
            lastTick = now;
            const bool more = view_.animate(dt);
            render();
            if (!more)
                updateTitle();
            continue;
        }
        if (msg.message == WM_QUIT)
            break;
        if (!animating)
            lastTick = Clock::now();
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return exitCode_;
}

void App::createGraphics() {
    const HWND hwnd = window_.hwnd();
    RECT rc{};
    GetClientRect(hwnd, &rc);
    gpu_ = std::make_unique<GpuDevice>();
    renderer_ = std::make_unique<Renderer>(*gpu_, hwnd, UINT(rc.right), UINT(rc.bottom));
    renderer_->setDpi(GetDpiForWindow(hwnd));
    cache_ = std::make_unique<ImageCache>(CacheBudget(*gpu_));
    scheduler_ = std::make_unique<DecodeScheduler>(*gpu_, [hwnd] { PostMessageW(hwnd, WM_APP_DECODED, 0, 0); });
    view_.setViewport(float(rc.right), float(rc.bottom));
}

void App::onDeviceLost() {
    // Driver actualizado, GPU reiniciada o desconectada: se recrea todo sin cerrar la app.
    // La vista (zoom, paneo, rotación) se conserva porque viewPath_ no cambia.
    if (++deviceResets_ > 3)
        THROW_HR(DXGI_ERROR_DEVICE_REMOVED);
    scheduler_.reset();
    displayed_.reset();
    cache_.reset();
    renderer_.reset();
    gpu_.reset();
    createGraphics();
    showCurrent();
}

void App::openFile(const std::wstring& path) {
    openStart_ = Clock::now();
    errors_.clear();
    noPreview_.clear();
    tooBigToPrefetch_.clear();
    folder_.open(path, window_.hwnd(), WM_APP_FOLDER_CHANGED);
    if (folder_.empty())
        return;
    currentPath_ = folder_.current();
    showCurrent();
    prewarmIsolation();
}

// Si en la carpeta hay formatos que se decodifican en el proceso aislado, se lanza uno ya:
// así la primera de esas imágenes no paga el arranque del proceso.
void App::prewarmIsolation() {
    for (size_t i = 0; i < folder_.size(); ++i) {
        const std::wstring& path = folder_.at(i);
        const size_t dot = path.find_last_of(L'.');
        std::wstring ext = dot == std::wstring::npos ? L"" : path.substr(dot + 1);
        std::ranges::transform(ext, ext.begin(), [](wchar_t c) { return wchar_t(std::towlower(c)); });
        if (ext == L"psd" || ext == L"psb" || ext == L"heic" || ext == L"heif" || ext == L"hif") {
            HostPool::Instance().prewarm();
            return;
        }
    }
}

void App::openDialog() {
    auto dialog = wil::CoCreateInstance<IFileOpenDialog>(CLSID_FileOpenDialog);
    const COMDLG_FILTERSPEC filters[] = {
        {L"Imágenes", L"*.jpg;*.jpeg;*.jpe;*.jfif;*.png;*.apng;*.gif;*.webp;*.avif;*.jxl;*.tif;*.tiff;*.bmp;*.dib;*.ico;*.jxr;*.wdp;*.dds"},
        {L"Todos los archivos", L"*.*"},
    };
    dialog->SetFileTypes(ARRAYSIZE(filters), filters);
    if (FAILED(dialog->Show(window_.hwnd())))
        return;
    wil::com_ptr<IShellItem> item;
    if (FAILED(dialog->GetResult(item.put())))
        return;
    wil::unique_cotaskmem_string path;
    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)))
        openFile(path.get());
}

void App::navigate(int delta) {
    if (folder_.empty())
        return;
    direction_ = delta < 0 ? -1 : 1;
    const auto last = ptrdiff_t(folder_.size()) - 1;
    navigateTo(size_t(std::clamp(ptrdiff_t(folder_.index()) + delta, ptrdiff_t(0), last)));
}

void App::navigateTo(size_t index) {
    if (folder_.empty() || index == folder_.index())
        return;
    folder_.moveTo(index);
    currentPath_ = folder_.current();
    showCurrent();
}

void App::showCurrent() {
    if (currentPath_.empty())
        return;

    const GpuImage* previous = displayed_.get();
    auto full = cache_->full(currentPath_);
    auto best = full ? full : cache_->preview(currentPath_);
    const auto error = errors_.find(currentPath_);
    if (best) {
        if (best != displayed_) {
            frame_ = 0;
            displayed_ = std::move(best);
        }
        displayedPath_ = currentPath_;
        displayedIsPreview_ = !full;
        message_.clear();
        if (viewPath_ != currentPath_) {
            view_.setImage(displayed_->width(), displayed_->height(), displayed_->info().orientation);
            viewPath_ = currentPath_;
        }
    } else if (error != errors_.end()) {
        displayed_.reset();
        displayedPath_.clear();
        viewPath_.clear();
        message_ = error->second;
    }
    // Si aún no hay nada de la imagen pedida se mantiene la anterior: sin parpadeos al navegar rápido.

    if (displayed_.get() != previous)
        syncAnimation();
    scheduleJobs();
    updateTitle();
    render();
    benchStep();
}

void App::scheduleJobs() {
    std::vector<DecodeJob> jobs;
    std::vector<std::wstring> keep{currentPath_};
    if (!cache_->full(currentPath_)) {
        // La vista previa se mantiene aunque la completa haya fallado: en imágenes mayores que el
        // límite de textura es lo único que se puede mostrar.
        RECT rc{};
        GetClientRect(window_.hwnd(), &rc);
        if (!cache_->preview(currentPath_) && !noPreview_.contains(currentPath_))
            jobs.push_back({currentPath_, DecodeKind::Preview, 0, UINT(rc.right), UINT(rc.bottom)});
        if (!errors_.contains(currentPath_))
            jobs.push_back({currentPath_, DecodeKind::Full, 1});
    }
    // Prefetch ±2, primero en la dirección en que se navega. Solo cuando la actual ya está
    // completa, para que no compita con ella por CPU, ancho de banda y GPU.
    const bool currentDone = cache_->full(currentPath_) || errors_.contains(currentPath_);
    int priority = 2;
    for (int distance = 1; currentDone && distance <= 2; ++distance) {
        for (const int sign : {direction_, -direction_}) {
            const ptrdiff_t i = ptrdiff_t(folder_.index()) + sign * distance;
            if (folder_.empty() || i < 0 || i >= ptrdiff_t(folder_.size()))
                continue;
            const std::wstring& path = folder_.at(size_t(i));
            // Una imagen teselada (~1 GB de RAM) solo se protege mientras es la actual.
            const auto cached = cache_->full(path);
            if (!cached || !cached->tiled())
                keep.push_back(path);
            if (!cached && !errors_.contains(path) && !tooBigToPrefetch_.contains(path))
                jobs.push_back({path, DecodeKind::Full, priority++, 0, 0, true});
        }
    }
    cache_->setProtected(std::move(keep));
    scheduler_->setJobs(std::move(jobs));
}

void App::onDecoded() {
    for (auto& out : scheduler_->takeResults()) {
        if (out.kind == DecodeKind::Preview && (out.skipped || !out.error.empty())) {
            // Un fallo de la vista previa no importa: la decodificación completa decide.
            noPreview_.insert(out.path);
            continue;
        }
        if (out.skipped) {  // precarga descartada por ser gigante: se decodifica al llegar a ella
            tooBigToPrefetch_.insert(out.path);
            continue;
        }
        if (!out.error.empty()) {
            errors_[out.path] = std::move(out.error);
            continue;
        }
        try {
            const auto uploadStart = Clock::now();
            cache_->put(out.path, out.kind == DecodeKind::Preview,
                        out.tiled ? std::make_shared<GpuImage>(*gpu_, std::move(out.tiled), out.info)
                                  : std::make_shared<GpuImage>(*gpu_, out.frames, out.info));
            if (bench_ && out.path == currentPath_ && benchPhase_ == 0)
                benchDetail_ += std::format("{}: decode={:.1f} upload={:.1f} at={:.1f}; ",
                                            out.kind == DecodeKind::Preview ? "preview" : "full", out.ms,
                                            MsSince(uploadStart), MsSince(openStart_));
        } catch (...) {
            if (out.kind == DecodeKind::Full)
                errors_[out.path] = L"No se pudo subir la imagen a la GPU.";
        }
    }
    showCurrent();
}

void App::onFolderChanged() {
    folder_.rescan();
    errors_.clear();
    noPreview_.clear();
    tooBigToPrefetch_.clear();
    if (folder_.empty()) {
        currentPath_.clear();
        displayed_.reset();
        message_ = kHint;
        updateTitle();
        render();
        return;
    }
    currentPath_ = folder_.current();
    showCurrent();
    prewarmIsolation();
}

void App::render() {
    // Sin nada que mostrar todavía (primera carga en curso) no se encola un frame vacío.
    if (!renderer_ || (!displayed_ && message_.empty()))
        return;
    bool ok = false;
    try {
        ok = renderer_->render(makeScene());
    } catch (...) {
    }
    if (!ok) {
        onDeviceLost();
        return;
    }
    if (bench_ && benchPhase_ == 5) {
        ++progressiveFrames_;
        if (!renderer_->tilesPending()) {
            benchPhase_ = 6;
            benchStep();
        }
    }
}

Scene App::makeScene() const {
    Scene scene;
    scene.image = displayed_.get();
    scene.frame = displayed_ && frame_ < displayed_->frameCount() ? frame_ : 0;
    scene.transform = view_.transform();
    scene.zoom = view_.zoom();
    scene.message = message_;
    scene.background = background();
    return scene;
}

// Programa el siguiente fotograma de la animación en pantalla (o detiene el temporizador).
void App::syncAnimation() {
    const HWND hwnd = window_.hwnd();
    KillTimer(hwnd, kAnimationTimer);
    if (displayed_ && displayed_->frameCount() > 1 && !IsIconic(hwnd))
        SetTimer(hwnd, kAnimationTimer, displayed_->frameDelay(frame_ % displayed_->frameCount()), nullptr);
}

D2D1_COLOR_F App::background() const {
    // Transparente sobre Mica; sólido en pantalla completa o en Windows 10.
    return window_.hasBackdrop() && !window_.isFullscreen() ? D2D1::ColorF(0, 0.0f) : D2D1::ColorF(0x202020);
}

void App::viewChanged() {
    render();
    updateTitle();
}

void App::updateTitle() {
    std::wstring title = L"Visor";
    if (!currentPath_.empty()) {
        const std::wstring position =
            folder_.empty() ? std::wstring() : std::format(L"{}/{} — ", folder_.index() + 1, folder_.size());
        if (displayed_ && displayedPath_ == currentPath_) {
            const auto& info = displayed_->info();
            const wchar_t* state = !displayedIsPreview_            ? L""
                                   : errors_.contains(currentPath_) ? L" (solo vista reducida)"
                                                                    : L" (cargando…)";
            std::wstring frames = info.hdr ? L" · HDR→SDR" : L"";
            if (displayed_->frameCount() > 1)
                frames += std::format(L" · {} fotogramas{}", displayed_->frameCount(),
                                     info.truncatedAnimation ? L" (recortada por memoria)" : L"");
            // Dimensiones tal como se ven, con la orientación EXIF aplicada.
            const bool swap = info.orientation >= 5;
            title = std::format(L"{} — {}{} {}×{}{} — {:.0f} %{} — Visor", FileName(currentPath_), position,
                                info.format, swap ? info.height : info.width, swap ? info.width : info.height, frames,
                                view_.zoom() * 100.0f, state);
        } else {
            title = std::format(L"{} — {}Visor", FileName(currentPath_), position);
        }
    }
    SetWindowTextW(window_.hwnd(), title.c_str());
}

// --bench: tiempo hasta la vista previa y hasta la imagen completa, y después
// el paso a la siguiente imagen ya precargada. Escribe una línea y sale.
void App::benchStep() {
    // Fases: 0 carga de la actual, 1 espera al prefetch, 3 espera de asentamiento, 4 navegar, 2 fin.
    // Fases extra de --progressive: 5 subiendo tiles por el bucle principal, 6 completado.
    if (!bench_ || benchPhase_ == 2 || benchPhase_ == 3 || benchPhase_ == 5)
        return;
    const auto finish = [&](double nextMs) {
        benchPhase_ = 2;
        exitCode_ = benchFullMs_ >= 0 ? 0 : 1;
        WriteOutput(std::format("ok={} preview_ms={:.2f} full_ms={:.2f} process_start_to_full_ms={:.2f} "
                                "next_ms={:.2f} (wait={:.2f} draw={:.2f} present={:.2f}) folder_size={} cache_mb={}/{}\n",
                                exitCode_ == 0 ? 1 : 0, benchPreviewMs_, benchFullMs_, benchProcessMs_, nextMs,
                                renderer_->lastWaitMs, renderer_->lastDrawMs, renderer_->lastPresentMs,
                                folder_.size(), cache_->used() >> 20, cache_->budget() >> 20));
        WriteOutput("  " + benchDetail_ + "\n");
        PostQuitMessage(exitCode_);
    };

    if (benchPhase_ == 6) {
        // Todos los tiles llegaron por la vía normal: el volcado no sube ninguno más.
        benchDetail_ += std::format("progressive_frames={} progressive_ms={:.1f}; ", progressiveFrames_,
                                    MsSince(progressiveStart_));
        benchDetail_ += renderer_->renderToFile(makeScene(), dumpPath_) ? "dump=ok" : "dump=error";
        return finish(-1);
    }
    if (benchPhase_ == 0) {
        if (displayed_ && displayedPath_ == currentPath_) {
            benchDetail_ += std::format("frame: wait={:.1f} draw={:.1f} present={:.1f}; ", renderer_->lastWaitMs,
                                        renderer_->lastDrawMs, renderer_->lastPresentMs);
            if (displayedIsPreview_ && benchPreviewMs_ < 0)
                benchPreviewMs_ = MsSince(openStart_);
            if (!displayedIsPreview_) {
                benchFullMs_ = MsSince(openStart_);
                benchProcessMs_ = MsSinceProcessStart();
                benchPhase_ = 1;
                const auto& info = displayed_->info();
                const std::wstring format = info.format;
                benchDetail_ += std::format("format={} frames={} orientation={} size={}x{}; ",
                                            std::string(format.begin(), format.end()), displayed_->frameCount(),
                                            info.orientation, info.width, info.height);
                if (!dumpPath_.empty()) {
                    if (dumpZoom_ > 0)
                        view_.setZoomImmediately(dumpZoom_);
                    if (dumpProgressive_) {
                        // El bucle principal sigue dibujando mientras queden tiles; render() avisa al acabar.
                        benchPhase_ = 5;
                        progressiveStart_ = Clock::now();
                        render();
                        return;
                    }
                    Scene scene = makeScene();
                    scene.allTiles = true;
                    const auto dumpStart = Clock::now();
                    benchDetail_ += renderer_->renderToFile(scene, dumpPath_) ? "dump=ok" : "dump=error";
                    benchDetail_ += std::format(" (render={:.1f} ms)", MsSince(dumpStart));
                    return finish(-1);
                }
            }
        }
        if (benchPhase_ == 0 && errors_.contains(currentPath_)) {
            // La completa falló (p. ej. demasiado grande): se espera a la vista reducida, si se pidió.
            if (!cache_->preview(currentPath_) && !noPreview_.contains(currentPath_))
                return;
            const std::wstring& error = errors_[currentPath_];
            benchDetail_ += "error=" + std::string(error.begin(), error.end());
            if (displayed_ && displayedPath_ == currentPath_ && !dumpPath_.empty())
                benchDetail_ += renderer_->renderToFile(makeScene(), dumpPath_) ? "; dump=preview" : "; dump=error";
            return finish(-1);
        }
    }
    if (benchPhase_ == 1) {
        const size_t next = folder_.index() + 1;
        if (next >= folder_.size() || errors_.contains(folder_.at(next)) || tooBigToPrefetch_.contains(folder_.at(next)))
            return finish(-1);
        // Se espera a que termine todo el prefetch (±2) y a que la GPU se asiente,
        // que es la situación normal cuando el usuario pasa a la siguiente imagen.
        for (size_t i = folder_.index() > 2 ? folder_.index() - 2 : 0; i <= next + 1 && i < folder_.size(); ++i) {
            if (!cache_->full(folder_.at(i)) && !errors_.contains(folder_.at(i)) && !tooBigToPrefetch_.contains(folder_.at(i)))
                return;
        }
        benchPhase_ = 3;
        SetTimer(window_.hwnd(), kBenchTimer, 300, nullptr);
    }
    if (benchPhase_ == 4) {
        benchPhase_ = 2;  // evita reentrar desde showCurrent
        const auto start = Clock::now();
        navigate(+1);
        finish(MsSince(start));
    }
}

LRESULT App::handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_SIZE:
        syncAnimation();  // pausa la animación mientras está minimizada
        if (renderer_ && wp != SIZE_MINIMIZED) {
            try {
                renderer_->resize(LOWORD(lp), HIWORD(lp));
            } catch (...) {
                onDeviceLost();
            }
            view_.setViewport(float(LOWORD(lp)), float(HIWORD(lp)));
            viewChanged();
        }
        return 0;

    case WM_PAINT:
        ValidateRect(hwnd, nullptr);
        render();
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_DPICHANGED: {
        const auto* rc = reinterpret_cast<const RECT*>(lp);
        if (renderer_)
            renderer_->setDpi(HIWORD(wp));
        SetWindowPos(hwnd, nullptr, rc->left, rc->top, rc->right - rc->left, rc->bottom - rc->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }

    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
        const UINT dpi = GetDpiForWindow(hwnd);
        mmi->ptMinTrackSize = {MulDiv(320, int(dpi), 96), MulDiv(240, int(dpi), 96)};
        return 0;
    }

    case WM_MOUSEWHEEL: {
        POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(hwnd, &p);
        const float notches = float(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA;
        view_.zoomAt(std::pow(1.25f, notches), {float(p.x), float(p.y)});
        viewChanged();
        return 0;
    }

    case WM_LBUTTONDOWN:
        SetCapture(hwnd);
        dragging_ = true;
        lastMouse_ = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        return 0;

    case WM_MOUSEMOVE:
        if (dragging_) {
            const POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            view_.pan(float(p.x - lastMouse_.x), float(p.y - lastMouse_.y));
            lastMouse_ = p;
            render();
        }
        return 0;

    case WM_LBUTTONUP:
        ReleaseCapture();
        return 0;

    case WM_CAPTURECHANGED:
        dragging_ = false;
        return 0;

    case WM_LBUTTONDBLCLK:
        view_.toggleFitActual();
        viewChanged();
        return 0;

    case WM_XBUTTONUP:
        navigate(GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? -1 : 1);
        return TRUE;

    case WM_KEYDOWN: {
        const bool ctrl = GetKeyState(VK_CONTROL) < 0;
        const bool shift = GetKeyState(VK_SHIFT) < 0;
        switch (wp) {
        case VK_RIGHT:
        case VK_NEXT:
        case VK_SPACE:
            navigate(+1);
            break;
        case VK_LEFT:
        case VK_PRIOR:
        case VK_BACK:
            navigate(-1);
            break;
        case VK_HOME:
            direction_ = 1;
            navigateTo(0);
            break;
        case VK_END:
            direction_ = -1;
            if (!folder_.empty())
                navigateTo(folder_.size() - 1);
            break;
        case 'O':
            if (ctrl)
                openDialog();
            break;
        case 'R':
            view_.rotate(shift ? -1 : 1);
            viewChanged();
            break;
        case '0':
        case VK_NUMPAD0:
            view_.fit();
            viewChanged();
            break;
        case '1':
        case VK_NUMPAD1:
            view_.actualSize();
            viewChanged();
            break;
        case VK_ADD:
        case VK_OEM_PLUS:
            view_.zoomCentered(1.25f);
            viewChanged();
            break;
        case VK_SUBTRACT:
        case VK_OEM_MINUS:
            view_.zoomCentered(1.0f / 1.25f);
            viewChanged();
            break;
        case 'F':
        case VK_F11:
            window_.toggleFullscreen();
            render();
            break;
        case VK_ESCAPE:
            if (window_.isFullscreen()) {
                window_.toggleFullscreen();
                render();
            }
            break;
        }
        return 0;
    }

    case WM_DROPFILES: {
        const auto drop = reinterpret_cast<HDROP>(wp);
        wchar_t path[32768];
        if (DragQueryFileW(drop, 0, path, ARRAYSIZE(path)))
            openFile(path);
        DragFinish(drop);
        return 0;
    }

    case WM_APP_DECODED:
        onDecoded();
        return 0;

    case WM_TIMER:
        if (wp == kAnimationTimer && displayed_ && displayed_->frameCount() > 1) {
            frame_ = (frame_ + 1) % displayed_->frameCount();
            render();
            syncAnimation();
        } else if (wp == kBenchTimer) {
            KillTimer(hwnd, kBenchTimer);
            benchPhase_ = 4;
            benchStep();
        }
        return 0;

    case WM_APP_FOLDER_CHANGED:
        onFolderChanged();
        return 0;

    case WM_DESTROY:
        scheduler_.reset();
        PostQuitMessage(exitCode_);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
