#include "app/App.h"

#include <dxgi1_4.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <wil/resource.h>
#include <wil/result.h>
#include <windowsx.h>

#include "decode/Exif.h"
#include "isolation/DecodeHost.h"
#include "pipeline/MappedFile.h"

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <format>
#include <fstream>
#include <iterator>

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

constexpr ULONG_PTR kCopyOpenFile = 0x56495352;  // "VISR": WM_COPYDATA con una ruta a abrir
constexpr UINT_PTR kChromeTimer = 3;              // ocultar la interfaz / retirar avisos
constexpr double kFadeSeconds = 0.14;
// Hasta conocer la memoria de vídeo (al crear el dispositivo, unos 100–200 ms después de empezar).
constexpr uint64_t kStartupCacheBudget = 512ull << 20;             // fundido entre imágenes, breve

// Instancia única: entrega el archivo a una ventana de Visor ya abierta. false si no hay ninguna
// (o no respondió), y entonces esta instancia abre su propia ventana.
bool SendToRunningInstance(const std::wstring& file) {
    const HWND other = FindWindowW(L"VisorWindow", nullptr);
    if (!other)
        return false;
    std::wstring full(32768, L'\0');
    const DWORD length = GetFullPathNameW(file.c_str(), DWORD(full.size()), full.data(), nullptr);
    if (!length || length >= full.size())
        return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(other, &pid);
    AllowSetForegroundWindow(pid);  // para que la otra ventana pueda pasar al frente
    COPYDATASTRUCT data{kCopyOpenFile, DWORD((length + 1) * sizeof(wchar_t)), full.data()};
    DWORD_PTR result = 0;
    return SendMessageTimeoutW(other, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&data), SMTO_ABORTIFHUNG, 3000, &result) &&
           result;
}

App::FileStamp StampOf(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attributes))
        return {};
    return {(uint64_t(attributes.nFileSizeHigh) << 32) | attributes.nFileSizeLow,
            (uint64_t(attributes.ftLastWriteTime.dwHighDateTime) << 32) | attributes.ftLastWriteTime.dwLowDateTime};
}

std::wstring Widen(const std::string& text) {
    if (text.empty())
        return {};
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0);
    std::wstring wide(size_t(std::max(0, length)), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), wide.data(), length);
    return wide;
}

// Reloj de la interfaz, en segundos.
double Now() {
    static const auto start = Clock::now();
    return std::chrono::duration<double>(Clock::now() - start).count();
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
        } else if (args[i] == L"--new-window") {
            newWindow_ = true;
        } else if (args[i] == L"--show-ui") {
            showUi_ = true;  // --dump con la interfaz visible (y las miniaturas cargadas)
        } else if (args[i] == L"--show-info") {
            showUi_ = showInfo_ = true;
        } else if (args[i] == L"--show-help") {
            showUi_ = showHelp_ = true;
        } else if (args[i] == L"--hdr") {
            // Pruebas sin pantalla HDR: salida scRGB con blanco SDR de 200 nits y pico de 600.
            forcedDisplay_ = DisplayInfo{};
            forcedDisplay_->hdr = forcedDisplay_->osManaged = true;
            forcedDisplay_->sdrWhiteNits = 200;
            forcedDisplay_->maxNits = 600;
        } else if (args[i] == L"--display-peak" && i + 1 < args.size()) {
            const float peak = std::wcstof(args[++i].c_str(), nullptr);
            if (forcedDisplay_ && peak > 0)
                forcedDisplay_->maxNits = peak;
        } else if (args[i] == L"--icc" && i + 1 < args.size()) {
            // Pruebas: como si la pantalla tuviera ese perfil ICC.
            forcedDisplay_ = DisplayInfo{};
            std::ifstream in(args[++i], std::ios::binary);
            forcedDisplay_->icc.assign(std::istreambuf_iterator<char>(in), {});
        } else
            file = args[i];
    }

    // Instancia única: si ya hay un Visor abierto, abre allí el archivo y termina.
    if (!bench_ && !newWindow_ && !file.empty() && SendToRunningInstance(file))
        return 0;

    const auto mark = [&](const char* phase) {
        if (bench_)
            benchStartup_ += std::format("{}={:.1f} ", phase, MsSinceProcessStart());
    };
    mark("main");
    // El dispositivo D3D11 tarda 100–200 ms en el driver: se crea en paralelo con la ventana y con la
    // decodificación de la primera imagen (que mientras tanto escribe en RAM).
    auto d3d = std::async(std::launch::async, &GpuDevice::CreateD3D11);
    window_.create(instance, this);
    mark("window");
    // Los botones de la app en la barra de título reciben clics; el resto de la barra arrastra la ventana.
    window_.setInteractiveTest([this](POINT p) {
        return overlay_.hitTest({float(p.x), float(p.y)}).action != UiAction::None;
    });
    // Las pruebas automáticas no roban el foco; con --dump la ventana queda fuera de la pantalla.
    if (!dumpPath_.empty())
        SetWindowPos(window_.hwnd(), nullptr, -20000, -20000, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    overlay_.setDpi(GetDpiForWindow(window_.hwnd()));
    overlay_.setPinned(showUi_);
    if (showInfo_)
        overlay_.toggleInfo();
    if (showHelp_)
        overlay_.toggleHelp();
    updateLayout();
    // Visible ya, con Mica y los botones de sistema; el contenido llega con el dispositivo.
    ShowWindow(window_.hwnd(), bench_ ? SW_SHOWNOACTIVATE : showCommand);
    mark("shown");

    cache_ = std::make_unique<ImageCache>(kStartupCacheBudget);
    display_ = queryDisplay();  // antes de decodificar: decide el formato de las imágenes HDR
    startScheduler();
    if (!file.empty())
        openFile(file);
    else
        message_ = kHint;
    mark("open");
    createGraphics(d3d.get());
    mark("graphics");
    if (!displayed_ && message_.empty())
        renderer_->warmUp(background());
    render();
    mark("first_frame");

    MSG msg;
    auto lastTick = Clock::now();
    for (;;) {
        // Mientras el zoom/paneo se anima o faltan tiles por subir se procesan mensajes sin bloquear y se
        // dibuja cada fotograma (Present espera a la tasa de refresco); en reposo se duerme en GetMessage.
        const bool animating =
            view_.animating() || (renderer_ && renderer_->tilesPending()) || overlayAnimating_ || fading(Now());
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

void App::startScheduler() {
    gpuPromise_ = {};
    const HWND hwnd = window_.hwnd();
    scheduler_ = std::make_unique<DecodeScheduler>(gpuPromise_.get_future().share(),
                                                   [hwnd] { PostMessageW(hwnd, WM_APP_DECODED, 0, 0); });
    scheduler_->setHdrOutput(display_.hdr);
}

void App::createGraphics(GpuDevice::D3D d3d) {
    const HWND hwnd = window_.hwnd();
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const auto mark = [&](const char* phase) {
        if (bench_ && benchStartup_.size() < 300)
            benchStartup_ += std::format("{}={:.1f} ", phase, MsSinceProcessStart());
    };
    try {
        gpu_ = std::make_unique<GpuDevice>(std::move(d3d));
    } catch (...) {
        gpuPromise_.set_exception(std::current_exception());  // los trabajos que esperaban fallan
        throw;
    }
    gpuPromise_.set_value(gpu_.get());
    mark("device");
    if (bench_ && benchStartup_.size() < 300)
        benchStartup_ += "(" + gpu_->timings + ") ";
    renderer_ = std::make_unique<Renderer>(*gpu_, hwnd, UINT(rc.right), UINT(rc.bottom));
    mark("swapchain");
    renderer_->setDpi(GetDpiForWindow(hwnd));
    cache_->setBudget(CacheBudget(*gpu_));
    overlay_.releaseDeviceResources();
    overlay_.setDpi(GetDpiForWindow(hwnd));
    layoutWidth_ = -1;
    updateLayout();
    mark("scheduler");
    renderer_->setDisplay(display_);
    mark("display");
}

DisplayInfo App::queryDisplay() const {
    const HMONITOR monitor = MonitorFromWindow(window_.hwnd(), MONITOR_DEFAULTTONEAREST);
    DisplayInfo display = forcedDisplay_ ? *forcedDisplay_ : QueryDisplay(monitor);
    display.monitor = monitor;
    return display;
}

void App::refreshDisplay() {
    if (!renderer_)
        return;
    DisplayInfo display = queryDisplay();
    if (display == display_)
        return;
    const bool hdrChanged = display.hdr != display_.hdr;
    display_ = std::move(display);
    try {
        renderer_->setDisplay(display_);
    } catch (...) {
        onDeviceLost();
        return;
    }
    scheduler_->setHdrOutput(display_.hdr);
    if (hdrChanged) {
        // Las imágenes HDR se decodifican distinto en cada modo (float 16 o con tone-mapping a SDR).
        cache_->removeIf([](const GpuImage& image) { return image.info().hdr; });
        fadeFrom_.reset();
        if (displayed_ && displayed_->info().hdr) {
            displayed_.reset();
            displayedPath_.clear();
        }
        showCurrent();
    }
    render();
}

void App::updateLayout() {
    RECT rc{};
    GetClientRect(window_.hwnd(), &rc);
    if (rc.right <= 0 || rc.bottom <= 0)
        return;
    const Window::Caption caption = window_.caption();
    overlay_.setTitleBar(caption.height, caption.buttonsLeft);
    overlay_.setViewport(float(rc.right), float(rc.bottom));
    // La imagen ocupa lo que queda bajo la barra de título (todo, en pantalla completa).
    const float top = overlay_.contentTop();
    if (top != contentTop_ || float(rc.right) != layoutWidth_ || float(rc.bottom) != layoutHeight_) {
        contentTop_ = top;
        layoutWidth_ = float(rc.right);
        layoutHeight_ = float(rc.bottom);
        view_.setViewport(float(rc.right), std::max(1.0f, float(rc.bottom) - top));
    }
}

bool App::fading(double now) const {
    return fadeFrom_ && now - fadeStart_ < kFadeSeconds;
}

void App::onDeviceLost() {
    // Driver actualizado, GPU reiniciada o desconectada: se recrea todo sin cerrar la app.
    // La vista (zoom, paneo, rotación) se conserva porque viewPath_ no cambia.
    if (++deviceResets_ > 3)
        THROW_HR(DXGI_ERROR_DEVICE_REMOVED);
    scheduler_.reset();
    displayed_.reset();
    fadeFrom_.reset();
    thumbs_.clear();
    cache_ = std::make_unique<ImageCache>(kStartupCacheBudget);
    renderer_.reset();
    gpu_.reset();
    startScheduler();
    createGraphics();
    showCurrent();
}

void App::openFile(const std::wstring& path) {
    openStart_ = Clock::now();
    errors_.clear();
    noPreview_.clear();
    tooBigToPrefetch_.clear();
    noThumb_.clear();
    thumbs_.clear();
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
        {L"Imágenes", L"*.jpg;*.jpeg;*.jpe;*.jfif;*.png;*.apng;*.gif;*.webp;*.avif;*.jxl;*.heic;*.heif;*.hif;*.psd;*.psb;*.tif;*.tiff;*.bmp;*.dib;*.ico;*.jxr;*.wdp;*.dds"},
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
    const std::wstring previousPath = displayedPath_;
    auto full = cache_->full(currentPath_);
    auto best = full ? full : cache_->preview(currentPath_);
    const auto error = errors_.find(currentPath_);
    if (best) {
        if (best != displayed_) {
            // Otra imagen (no la versión completa de la misma): fundido desde la anterior tal como se veía.
            if (displayed_ && previousPath != currentPath_ && !bench_) {
                fadeFrom_ = displayed_;
                fadeTransform_ = view_.transform();
                fadeZoom_ = view_.zoom();
                fadeFrame_ = frame_ < displayed_->frameCount() ? frame_ : 0;
                fadeStart_ = Now();
            }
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
    // Miniaturas de la tira (y un margen), por detrás de todo lo demás.
    if (currentDone && folder_.size() > 1) {
        const ptrdiff_t reach = ptrdiff_t(overlay_.stripCapacity() / 2) + 2;
        for (ptrdiff_t d = 0; d <= reach; ++d) {
            for (const ptrdiff_t i : {ptrdiff_t(folder_.index()) + d, ptrdiff_t(folder_.index()) - d}) {
                if (i < 0 || i >= ptrdiff_t(folder_.size()) || (d == 0 && i != ptrdiff_t(folder_.index())))
                    continue;
                const std::wstring& path = folder_.at(size_t(i));
                if (!cache_->full(path) && !thumbs_.contains(path) && !noThumb_.contains(path) && !errors_.contains(path))
                    jobs.push_back({path, DecodeKind::Thumbnail, 100 + int(d)});
            }
        }
    }
    cache_->setProtected(std::move(keep));
    scheduler_->setJobs(std::move(jobs));
}

void App::onDecoded() {
    for (auto& out : scheduler_->takeResults()) {
        if (out.info.hdr && out.hdrMode != display_.hdr && out.kind != DecodeKind::Thumbnail)
            continue;  // decodificada para la otra pantalla: se vuelve a pedir
        if (out.kind == DecodeKind::Thumbnail) {
            try {
                if (out.skipped || !out.error.empty() || out.frames.empty())
                    noThumb_.insert(out.path);
                else
                    thumbs_[out.path] = std::make_shared<GpuImage>(*gpu_, out.frames, out.info);
            } catch (...) {
                noThumb_.insert(out.path);
            }
            continue;
        }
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
            if (out.kind == DecodeKind::Full)
                stamps_[out.path] = StampOf(out.path);
            if (bench_ && out.path == currentPath_ && benchPhase_ == 0)
                benchDetail_ += std::format("{}: decode={:.1f} upload={:.1f} at={:.1f}; ",
                                            out.kind == DecodeKind::Preview ? "preview" : "full", out.ms,
                                            MsSince(uploadStart), MsSince(openStart_));
        } catch (...) {
            if (out.kind == DecodeKind::Full)
                errors_[out.path] = L"No se pudo subir la imagen a la GPU.";
        }
    }
    // Las miniaturas lejanas se descartan (cada una son ~0,3 MB de VRAM).
    if (thumbs_.size() > 400) {
        std::unordered_set<std::wstring> window;
        const size_t index = folder_.index();
        for (size_t i = index > 100 ? index - 100 : 0; i < std::min(folder_.size(), index + 100); ++i)
            window.insert(folder_.at(i));
        std::erase_if(thumbs_, [&](const auto& entry) { return !window.contains(entry.first); });
    }
    showCurrent();
}

void App::onFolderChanged() {
    folder_.rescan();
    errors_.clear();
    noPreview_.clear();
    tooBigToPrefetch_.clear();
    noThumb_.clear();
    // Imágenes modificadas en disco desde que se decodificaron: fuera de la caché para recargarlas.
    for (auto it = stamps_.begin(); it != stamps_.end();) {
        if (StampOf(it->first) == it->second) {
            ++it;
            continue;
        }
        cache_->remove(it->first);
        thumbs_.erase(it->first);
        if (it->first == viewPath_)
            viewPath_.clear();  // puede cambiar de tamaño: se reajusta la vista
        if (it->first == infoPath_)
            infoPath_.clear();
        it = stamps_.erase(it);
    }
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
    const double now = Now();
    updateLayout();
    if (fadeFrom_ && !fading(now))
        fadeFrom_.reset();
    prepareOverlay(now);
    bool ok = false;
    try {
        ok = renderer_->render(makeScene(now));
    } catch (...) {
    }
    if (!ok) {
        onDeviceLost();
        return;
    }
    // Próximo cambio de la interfaz sin intervención (ocultarse, retirar un aviso).
    const double wake = overlay_.nextWake(now);
    if (wake > 0)
        SetTimer(window_.hwnd(), kChromeTimer, UINT(wake * 1000) + 16, nullptr);
    else
        KillTimer(window_.hwnd(), kChromeTimer);
    if (bench_ && benchPhase_ == 5) {
        ++progressiveFrames_;
        if (!renderer_->tilesPending()) {
            benchPhase_ = 6;
            benchStep();
        }
    }
}

void App::prepareOverlay(double now) {
    OverlayModel& m = overlayModel_;
    m.hasImage = !currentPath_.empty();
    m.fullscreen = window_.isFullscreen();
    m.title = FileName(currentPath_);
    m.subtitle = describe();
    m.loading = !currentPath_.empty() && !errors_.contains(currentPath_) &&
                (displayedPath_ != currentPath_ || displayedIsPreview_);

    // Tira: la actual en el centro y tantas vecinas como quepan.
    m.strip.clear();
    if (folder_.size() > 1) {
        const ptrdiff_t half = ptrdiff_t(overlay_.stripCapacity() / 2);
        const ptrdiff_t index = ptrdiff_t(folder_.index());
        for (ptrdiff_t i = std::max<ptrdiff_t>(0, index - half); i <= std::min(ptrdiff_t(folder_.size()) - 1, index + half); ++i) {
            const std::wstring& path = folder_.at(size_t(i));
            ThumbnailSlot slot;
            slot.index = size_t(i);
            slot.current = i == index;
            const auto thumb = thumbs_.find(path);
            if (thumb != thumbs_.end())
                slot.image = thumb->second.get();
            else if (path == displayedPath_ && displayed_)
                slot.image = displayed_.get();
            else if (const auto full = cache_->full(path))
                slot.image = full.get();
            m.strip.push_back(slot);
        }
    }

    if (overlay_.infoVisible()) {
        if (infoPath_ != currentPath_ || (displayed_ && displayedPath_ == currentPath_ && infoRows_.size() < 3))
            buildInfo();
        m.info = infoRows_;
    }
    overlayAnimating_ = overlay_.update(m, now);
}

// Datos del panel de información: archivo, imagen y, si hay, EXIF de la cámara.
void App::buildInfo() {
    infoPath_ = currentPath_;
    infoRows_.clear();
    if (currentPath_.empty())
        return;
    auto& rows = infoRows_;
    rows.emplace_back(L"Archivo", FileName(currentPath_));
    if (!folder_.empty())
        rows.emplace_back(L"Posición", std::format(L"{} de {}", folder_.index() + 1, folder_.size()));
    if (displayed_ && displayedPath_ == currentPath_) {
        const auto& info = displayed_->info();
        const bool swap = info.orientation >= 5;
        const uint32_t w = swap ? info.height : info.width, h = swap ? info.width : info.height;
        std::wstring format = info.format;
        if (info.hdr)
            format += L" · HDR → SDR";
        if (displayed_->frameCount() > 1)
            format += std::format(L" · {} fotogramas", displayed_->frameCount());
        if (displayed_->tiled())
            format += L" · teselada";
        rows.emplace_back(L"Formato", format);
        rows.emplace_back(L"Dimensiones", std::format(L"{} × {} px ({:.1f} MP)", w, h, double(w) * h / 1e6));
    }
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (GetFileAttributesExW(currentPath_.c_str(), GetFileExInfoStandard, &attributes)) {
        const double bytes = double((uint64_t(attributes.nFileSizeHigh) << 32) | attributes.nFileSizeLow);
        rows.emplace_back(L"Tamaño", bytes >= 1 << 20 ? std::format(L"{:.1f} MB", bytes / (1 << 20))
                                                       : std::format(L"{:.0f} KB", bytes / 1024));
        SYSTEMTIME utc{}, local{};
        if (FileTimeToSystemTime(&attributes.ftLastWriteTime, &utc) && SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local))
            rows.emplace_back(L"Modificado", std::format(L"{:02}/{:02}/{} {:02}:{:02}", local.wDay, local.wMonth, local.wYear,
                                                         local.wHour, local.wMinute));
    }

    MappedFile file;
    ExifSummary exif;
    if (!file.open(currentPath_) || !SafeFindExif(file.bytes(), exif))
        return;
    std::string camera = exif.model;
    if (!exif.make.empty() && exif.model.rfind(exif.make, 0) != 0)
        camera = exif.make + " " + exif.model;
    if (!camera.empty())
        rows.emplace_back(L"Cámara", Widen(camera));
    if (!exif.lens.empty())
        rows.emplace_back(L"Objetivo", Widen(exif.lens));
    if (exif.dateTaken.size() >= 16)  // "AAAA:MM:DD HH:MM:SS"
        rows.emplace_back(L"Fecha de captura", Widen(exif.dateTaken.substr(8, 2) + "/" + exif.dateTaken.substr(5, 2) + "/" +
                                                     exif.dateTaken.substr(0, 4) + " " + exif.dateTaken.substr(11, 5)));
    std::wstring exposure;
    if (exif.exposure > 0)
        exposure = exif.exposure < 1 ? std::format(L"1/{:.0f} s", 1 / exif.exposure) : std::format(L"{:g} s", exif.exposure);
    if (exif.fNumber > 0)
        exposure += std::format(L"{}f/{:.1f}", exposure.empty() ? L"" : L" · ", exif.fNumber);
    if (exif.iso > 0)
        exposure += std::format(L"{}ISO {}", exposure.empty() ? L"" : L" · ", exif.iso);
    if (!exposure.empty())
        rows.emplace_back(L"Exposición", exposure);
    if (exif.focal > 0)
        rows.emplace_back(L"Distancia focal", std::format(L"{:g} mm", exif.focal));
}

void App::performAction(const Overlay::Hit& hit) {
    switch (hit.action) {
    case UiAction::Previous: navigate(-1); break;
    case UiAction::Next: navigate(+1); break;
    case UiAction::RotateLeft: view_.rotate(-1); viewChanged(); break;
    case UiAction::RotateRight: view_.rotate(1); viewChanged(); break;
    case UiAction::FitToggle: view_.toggleFitActual(); viewChanged(); break;
    case UiAction::Delete: deleteCurrent(); break;
    case UiAction::Info: overlay_.toggleInfo(); render(); break;
    case UiAction::Help: overlay_.toggleHelp(); render(); break;
    case UiAction::Fullscreen: window_.toggleFullscreen(); render(); break;
    case UiAction::Thumbnail:
        direction_ = hit.index < folder_.index() ? -1 : 1;
        navigateTo(hit.index);
        break;
    case UiAction::None: break;
    }
}

// A la papelera (recuperable). Sin FOF_NOCONFIRMATION: si la unidad no tiene papelera, Windows
// pregunta antes de borrar definitivamente. FOFX_ADDUNDORECORD permite deshacerlo con Ctrl+Z en el Explorador.
void App::deleteCurrent() {
    if (currentPath_.empty())
        return;
    const std::wstring path = currentPath_;
    auto operation = wil::CoCreateInstanceNoThrow<IFileOperation>(CLSID_FileOperation);
    wil::com_ptr<IShellItem> item;
    BOOL aborted = FALSE;
    const bool ok = operation && SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(item.put()))) &&
                    SUCCEEDED(operation->SetOperationFlags(FOF_ALLOWUNDO | FOFX_RECYCLEONDELETE | FOFX_ADDUNDORECORD)) &&
                    SUCCEEDED(operation->SetOwnerWindow(window_.hwnd())) &&
                    SUCCEEDED(operation->DeleteItem(item.get(), nullptr)) && SUCCEEDED(operation->PerformOperations()) &&
                    SUCCEEDED(operation->GetAnyOperationsAborted(&aborted)) && !aborted &&
                    GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES;
    if (!ok) {
        overlay_.showToast(L"No se pudo enviar a la papelera", Now());
        render();
        return;
    }
    overlay_.showToast(std::format(L"«{}» enviado a la papelera", FileName(path)), Now());
    cache_->remove(path);
    thumbs_.erase(path);
    stamps_.erase(path);
    onFolderChanged();  // la siguiente ocupa su lugar
}

Scene App::makeScene(double now) const {
    Scene scene;
    scene.overlay = &overlay_;
    scene.overlayModel = &overlayModel_;
    scene.now = now;
    scene.image = displayed_.get();
    scene.frame = displayed_ && frame_ < displayed_->frameCount() ? frame_ : 0;
    const auto offset = D2D1::Matrix3x2F::Translation(0, contentTop_);
    scene.transform = view_.transform() * offset;
    scene.zoom = view_.zoom();
    scene.top = contentTop_;
    if (displayed_ && displayed_->hdrPixels())
        scene.contentPeakNits = displayed_->info().peakNits;
    if (fadeFrom_ && fading(now)) {
        const float t = std::clamp(float((now - fadeStart_) / kFadeSeconds), 0.0f, 1.0f);
        scene.fade = t * t * (3 - 2 * t);  // smoothstep
        scene.fadeFrom = fadeFrom_.get();
        scene.fadeFrame = fadeFrame_;
        scene.fadeTransform = fadeTransform_ * offset;
        scene.fadeZoom = fadeZoom_;
        if (fadeFrom_->hdrPixels())
            scene.contentPeakNits = std::max(scene.contentPeakNits, fadeFrom_->info().peakNits);
    }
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

std::wstring App::describe() const {
    if (currentPath_.empty())
        return {};
    std::wstring text;
    if (displayed_ && displayedPath_ == currentPath_) {
        const auto& info = displayed_->info();
        // Dimensiones tal como se ven, con la orientación EXIF aplicada.
        const bool swap = info.orientation >= 5;
        text = std::format(L"{} · {}×{}", info.format, swap ? info.height : info.width, swap ? info.width : info.height);
        if (info.hdr)
            text += L" · HDR→SDR";
        if (displayed_->frameCount() > 1)
            text += std::format(L" · {} fotogramas{}", displayed_->frameCount(),
                                info.truncatedAnimation ? L" (recortada por memoria)" : L"");
    } else if (const auto error = errors_.find(currentPath_); error != errors_.end()) {
        text = error->second;
    }
    if (!folder_.empty())
        text += std::format(L"{}{}/{}", text.empty() ? L"" : L" · ", folder_.index() + 1, folder_.size());
    if (displayed_ && displayedPath_ == currentPath_) {
        text += std::format(L" · {:.0f} %", view_.zoom() * 100.0f);
        if (displayedIsPreview_)
            text += errors_.contains(currentPath_) ? L" (solo vista reducida)" : L" (cargando…)";
    } else if (!errors_.contains(currentPath_)) {
        text += L" · cargando…";
    }
    return text;
}

void App::updateTitle() {
    const std::wstring title =
        currentPath_.empty() ? L"Visor" : std::format(L"{} — {} — Visor", FileName(currentPath_), describe());
    SetWindowTextW(window_.hwnd(), title.c_str());
}

bool App::stripReady() const {
    return std::ranges::all_of(overlayModel_.strip, [&](const ThumbnailSlot& slot) {
        const std::wstring& path = folder_.at(slot.index);
        return slot.image || noThumb_.contains(path) || errors_.contains(path);
    });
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
        WriteOutput("  startup: " + benchStartup_ + "\n");
        WriteOutput(std::format("  display: hdr={} os_managed={} sdr_white={:.0f} peak={:.0f} icc_bytes={} lut={}\n",
                                display_.hdr ? 1 : 0, display_.osManaged ? 1 : 0, display_.sdrWhiteNits, display_.maxNits,
                                display_.icc.size(), renderer_->colorManaged() ? 1 : 0));
        PostQuitMessage(exitCode_);
    };

    if (benchPhase_ == 6) {
        // Todos los tiles llegaron por la vía normal: el volcado no sube ninguno más.
        benchDetail_ += std::format("progressive_frames={} progressive_ms={:.1f}; ", progressiveFrames_,
                                    MsSince(progressiveStart_));
        prepareOverlay(Now());
        benchDetail_ += renderer_->renderToFile(makeScene(Now()), dumpPath_) ? "dump=ok" : "dump=error " + renderer_->lastDumpError;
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
                if (!dumpPath_.empty())
                    benchPhase_ = 7;  // volcado (con la interfaz, tras cargar las miniaturas)
            }
        }
        if (benchPhase_ == 0 && errors_.contains(currentPath_)) {
            // La completa falló (p. ej. demasiado grande): se espera a la vista reducida, si se pidió.
            if (!cache_->preview(currentPath_) && !noPreview_.contains(currentPath_))
                return;
            const std::wstring& error = errors_[currentPath_];
            benchDetail_ += "error=" + std::string(error.begin(), error.end());
            if (displayed_ && displayedPath_ == currentPath_ && !dumpPath_.empty())
                benchDetail_ += renderer_->renderToFile(makeScene(Now()), dumpPath_) ? "; dump=preview" : "; dump=error " + renderer_->lastDumpError;
            return finish(-1);
        }
    }
    if (benchPhase_ == 7) {
        prepareOverlay(Now());
        if (showUi_ && !stripReady())
            return;  // se vuelve a intentar al llegar cada miniatura
        benchPhase_ = 1;
        if (dumpZoom_ > 0)
            view_.setZoomImmediately(dumpZoom_);
        if (dumpProgressive_) {
            // El bucle principal sigue dibujando mientras queden tiles; render() avisa al acabar.
            benchPhase_ = 5;
            progressiveStart_ = Clock::now();
            render();
            return;
        }
        prepareOverlay(Now());
        Scene scene = makeScene(Now());
        scene.allTiles = true;
        const auto dumpStart = Clock::now();
        benchDetail_ += renderer_->renderToFile(scene, dumpPath_) ? "dump=ok" : "dump=error " + renderer_->lastDumpError;
        benchDetail_ += std::format(" (render={:.1f} ms)", MsSince(dumpStart));
        if (renderer_->hdrOutput())
            benchDetail_ += std::format("; hdr: pixels={} peak={:.0f} nits", displayed_ && displayed_->hdrPixels() ? "fp16" : "8bit",
                                        renderer_->lastDumpPeakNits);
        if (renderer_->colorManaged())
            benchDetail_ += "; icc=lut";
        return finish(-1);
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
    LRESULT frameResult = 0;
    if (window_.frameMessage(hwnd, msg, wp, lp, frameResult))
        return frameResult;
    switch (msg) {
    case WM_ACTIVATE:
        overlay_.setActive(LOWORD(wp) != WA_INACTIVE);
        if (LOWORD(wp) != WA_INACTIVE)
            refreshDisplay();  // el blanco SDR o el perfil pueden haber cambiado en Configuración
        render();
        break;

    case WM_DISPLAYCHANGE:
        refreshDisplay();  // HDR activado/desactivado, resolución, otra pantalla
        break;

    case WM_WINDOWPOSCHANGED:
        if (renderer_ && MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) != display_.monitor)
            refreshDisplay();  // la ventana pasó a otra pantalla
        break;

    case WM_SIZE:
        syncAnimation();  // pausa la animación mientras está minimizada
        if (renderer_ && wp != SIZE_MINIMIZED) {
            try {
                renderer_->resize(LOWORD(lp), HIWORD(lp));
            } catch (...) {
                onDeviceLost();
            }
            updateLayout();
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
        overlay_.setDpi(HIWORD(wp));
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
        view_.zoomAt(std::pow(1.25f, notches), {float(p.x), float(p.y) - contentTop_});
        viewChanged();
        return 0;
    }

    case WM_LBUTTONDOWN: {
        // Un clic en la interfaz (botón o miniatura) no empieza un arrastre.
        const Overlay::Hit hit = overlay_.hitTest({float(GET_X_LPARAM(lp)), float(GET_Y_LPARAM(lp))});
        if (hit.action != UiAction::None) {
            performAction(hit);
            return 0;
        }
        SetCapture(hwnd);
        dragging_ = true;
        lastMouse_ = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        return 0;
    }

    case WM_MOUSEMOVE: {
        const POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        if (!trackingMouse_) {
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
            trackingMouse_ = TrackMouseEvent(&track);
        }
        const bool changed = overlay_.onMouseMove({float(p.x), float(p.y)}, Now());
        if (dragging_) {
            view_.pan(float(p.x - lastMouse_.x), float(p.y - lastMouse_.y));
            lastMouse_ = p;
            render();
        } else if (changed) {
            render();
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        trackingMouse_ = false;
        if (overlay_.onMouseLeave())
            render();
        return 0;

    case WM_SETCURSOR:
        // En pantalla completa, con la interfaz oculta, también se oculta el cursor.
        if (LOWORD(lp) == HTCLIENT && window_.isFullscreen() && !overlay_.chromeVisible()) {
            SetCursor(nullptr);
            return TRUE;
        }
        break;

    case WM_LBUTTONUP:
        ReleaseCapture();
        return 0;

    case WM_CAPTURECHANGED:
        dragging_ = false;
        return 0;

    case WM_LBUTTONDBLCLK: {
        // El segundo clic de un doble clic sobre un botón cuenta como otra pulsación.
        const Overlay::Hit hit = overlay_.hitTest({float(GET_X_LPARAM(lp)), float(GET_Y_LPARAM(lp))});
        if (hit.action != UiAction::None) {
            performAction(hit);
            return 0;
        }
        view_.toggleFitActual();
        viewChanged();
        return 0;
    }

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
            if (overlay_.helpVisible()) {
                overlay_.toggleHelp();
                render();
            } else if (window_.isFullscreen()) {
                window_.toggleFullscreen();
                render();
            }
            break;
        case 'I':
            overlay_.toggleInfo();
            render();
            break;
        case 'H':
        case VK_F1:
            overlay_.toggleHelp();
            render();
            break;
        case VK_DELETE:
            deleteCurrent();
            break;
        }
        return 0;
    }

    case WM_COPYDATA: {
        // Otra instancia de Visor nos pasa un archivo (instancia única). Las ventanas de prueba no aceptan.
        const auto* data = reinterpret_cast<const COPYDATASTRUCT*>(lp);
        if (bench_ || !data || data->dwData != kCopyOpenFile || data->cbData < sizeof(wchar_t) ||
            data->cbData % sizeof(wchar_t))
            return FALSE;
        std::wstring path(static_cast<const wchar_t*>(data->lpData), data->cbData / sizeof(wchar_t));
        path.erase(std::find(path.begin(), path.end(), L'\0'), path.end());
        openFile(path);
        if (IsIconic(hwnd))
            ShowWindow(hwnd, SW_RESTORE);
        SetForegroundWindow(hwnd);
        return TRUE;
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
        } else if (wp == kChromeTimer) {
            KillTimer(hwnd, kChromeTimer);
            render();  // la interfaz empieza a ocultarse o el aviso a desvanecerse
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
