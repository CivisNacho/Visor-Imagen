#include "app/App.h"

#include "app/Trace.h"

#include <dwmapi.h>
#include <dxgi1_4.h>
#include <psapi.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <wil/resource.h>
#include <wil/result.h>
#include <windowsx.h>

#include "decode/Exif.h"
#include "i18n/Strings.h"
#include "isolation/DecodeHost.h"
#include "pipeline/MappedFile.h"

#include <algorithm>
#include <filesystem>
#include <cmath>
#include <cwctype>
#include <format>
#include <fstream>
#include <iterator>

namespace {

constexpr UINT WM_APP_DECODED = WM_APP + 1;
constexpr UINT WM_APP_FOLDER_CHANGED = WM_APP + 2;
constexpr UINT WM_APP_NEXT_FRAME = WM_APP + 3;
constexpr UINT WM_APP_LEAVE_BACKGROUND = WM_APP + 4;  // WM_APP + 5: App::kResidentExitMessage
constexpr UINT WM_APP_UPDATE = WM_APP + 6;
constexpr UINT_PTR kBenchTimer = 1;
constexpr UINT_PTR kBurstTimer = 4;

using Clock = std::chrono::steady_clock;

double MsSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

double MsSince(FILETIME start) {
    FILETIME now;
    GetSystemTimePreciseAsFileTime(&now);
    const auto ticks = [](FILETIME f) { return (uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    return double(ticks(now) - ticks(start)) / 10000.0;
}

double MsSinceProcessStart() {
    FILETIME creation, exit, kernel, user;
    GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user);
    return MsSince(creation);
}

std::wstring FileName(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

std::string Utf8(std::wstring_view text) {
    std::string result(size_t(WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), result.data(), int(result.size()), nullptr, nullptr);
    return result;
}

// Salida del modo --bench (UTF-8): stdout heredado (redirección) y depurador. En una consola, como
// UTF-16, para que los acentos se vean bien sea cual sea su página de códigos.
void WriteOutput(const std::string& text) {
    std::wstring wide(size_t(MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0)), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), wide.data(), int(wide.size()));
    const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out && out != INVALID_HANDLE_VALUE) {
        DWORD written = 0, mode = 0;
        if (GetConsoleMode(out, &mode))
            WriteConsoleW(out, wide.data(), DWORD(wide.size()), &written, nullptr);
        else
            WriteFile(out, text.data(), DWORD(text.size()), &written, nullptr);
    }
    OutputDebugStringW(wide.c_str());
}

// Memoria de vídeo para la caché: 3/4 de lo que el sistema concede ahora al proceso (el presupuesto baja cuando
// otras aplicaciones la piden) menos lo que el visor usa fuera de la caché. Se consulta en cada navegación, así
// que la caché cede memoria en cuanto otro proceso la necesita. En GPUs integradas la "VRAM" es RAM del sistema:
// como mucho 512 MB. `overBudget`: el proceso ya usa más de lo que el sistema le concede.
uint64_t CacheBudget(const GpuDevice& gpu, uint64_t cacheUsed, bool* overBudget = nullptr) {
    constexpr uint64_t kMin = 128ull << 20;
    D3D11_FEATURE_DATA_D3D11_OPTIONS2 options{};
    const bool unified = SUCCEEDED(gpu.d3d()->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS2, &options,
                                                                  sizeof(options))) &&
                         options.UnifiedMemoryArchitecture;
    const uint64_t kMax = unified ? 512ull << 20 : UINT64_MAX;
    wil::com_ptr<IDXGIAdapter> adapter;
    DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
    if (FAILED(gpu.dxgi()->GetAdapter(adapter.put())))
        return kMin;
    const auto adapter3 = adapter.try_query<IDXGIAdapter3>();
    if (!adapter3 || FAILED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory)))
        return kMin;
    if (overBudget)
        *overBudget = memory.CurrentUsage > memory.Budget;
    const uint64_t other = memory.CurrentUsage > cacheUsed ? memory.CurrentUsage - cacheUsed : 0;
    const uint64_t available = memory.Budget > other ? memory.Budget - other : 0;
    return std::clamp(available / 4 * 3, kMin, kMax);
}

// Control de zoom: el 100 % está en el centro y el zoom cambia despacio a su alrededor y cada vez más rápido
// hacia los extremos (exponente cuadrático sobre la escala logarítmica de cada mitad).
float SliderToZoom(float t, float lo, float hi) {
    const float u = 2 * t - 1, a = u * u;
    return u < 0 ? std::pow(lo, a) : std::pow(hi, a);
}

float ZoomToSlider(float zoom, float lo, float hi) {
    const float a = zoom < 1 ? std::sqrt(std::clamp(std::log(zoom) / std::log(lo), 0.0f, 1.0f))
                             : std::sqrt(std::clamp(std::log(zoom) / std::log(hi), 0.0f, 1.0f));
    return 0.5f + (zoom < 1 ? -a : a) / 2;
}

constexpr UINT_PTR kChromeTimer = 3;              // ocultar la interfaz / retirar avisos
constexpr UINT_PTR kIdleCacheTimer = 6;           // tiempo en la misma imagen tras el que se vacía la caché
constexpr UINT kIdleCacheMs = 15'000;
constexpr UINT_PTR kSettleTimer = 7;              // --bench --settle
constexpr double kFadeSeconds = 0.14;
// Hasta conocer la memoria de vídeo (al crear el dispositivo, unos 100–200 ms después de empezar).
constexpr uint64_t kStartupCacheBudget = 512ull << 20;             // fundido entre imágenes, breve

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

// Fecha y hora con el formato regional del usuario (sin segundos).
std::wstring FormatDateTime(const SYSTEMTIME& time) {
    wchar_t date[64]{}, clock[64]{};
    GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, &time, nullptr, date, int(std::size(date)), nullptr);
    GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &time, nullptr, clock, int(std::size(clock)));
    return std::wstring(date) + L" " + clock;
}

// Modo de las aplicaciones en Configuración > Personalización > Colores. Sin el valor, Windows es claro.
bool LightMode() {
    DWORD light = 1, size = sizeof(light);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme",
                 RRF_RT_REG_DWORD, nullptr, &light, &size);
    return light != 0;
}

// Color de énfasis de Windows, en la variante que usan los controles: clara sobre fondo oscuro (segunda entrada de
// la paleta, en RGBA) y oscura sobre fondo claro (quinta). Sin paleta, el azul por defecto.
UINT32 AccentColor(bool light) {
    BYTE palette[32]{};
    DWORD size = sizeof(palette);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Accent", L"AccentPalette",
                     RRF_RT_REG_BINARY, nullptr, palette, &size) == ERROR_SUCCESS && size == sizeof(palette)) {
        const BYTE* color = palette + (light ? 16 : 4);
        return (UINT32(color[0]) << 16) | (UINT32(color[1]) << 8) | color[2];
    }
    return light ? 0x005FB8 : 0x60CDFF;
}

// Reloj de la interfaz, en segundos.
double Now() {
    static const auto start = Clock::now();
    return std::chrono::duration<double>(Clock::now() - start).count();
}

}  // namespace

static bool ProbeImageSize(const std::wstring& path, float& width, float& height);

int App::run(HINSTANCE instance, int showCommand, std::span<const std::wstring> args) {
    std::wstring file;
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == L"--bench")
            bench_ = true;
        else if (args[i] == L"--resident")
            resident_ = true;  // con --bench, informa de cada imagen que recibe y vuelve a ocultarse
        else if (args[i] == L"--burst" && i + 1 < args.size())
            burstLeft_ = std::wcstol(args[++i].c_str(), nullptr, 10);  // --bench: N pasos (negativo: hacia atrás) y espera a la completa
        else if (args[i] == L"--gpu" && i + 1 < args.size())
            dedicatedGpu_ = args[++i] == L"dedicated";  // pruebas: la GPU de alto rendimiento
        else if (args[i] == L"--burst-return" && i + 1 < args.size())
            burstReturn_ = std::wcstol(args[++i].c_str(), nullptr, 10);  // tras --burst, M pasos de vuelta (cambio de dirección)
        else if (args[i] == L"--settle")
            benchSettle_ = true;  // --bench: vuelve a medir la memoria 1,5 s después (precargas y Trim terminados)
        else if (args[i] == L"--burst-ms" && i + 1 < args.size())
            burstMs_ = UINT(std::wcstoul(args[++i].c_str(), nullptr, 10));  // intervalo de --burst (33 = autorrepetición)
        else if (args[i] == L"--dump" && i + 1 < args.size()) {
            bench_ = true;
            dumpPath_ = args[++i];
        } else if (args[i] == L"--zoom" && i + 1 < args.size()) {
            dumpZoom_ = std::wcstof(args[++i].c_str(), nullptr);  // --dump con un zoom centrado concreto
        } else if (args[i] == L"--ui-frames" && i + 1 < args.size()) {
            uiFrames_ = int(std::wcstol(args[++i].c_str(), nullptr, 10));  // --dump: antes, N fotogramas para medir el dibujo
        } else if (args[i] == L"--play" && i + 1 < args.size()) {
            playSeconds_ = std::wcstod(args[++i].c_str(), nullptr);  // --dump tras reproducir S segundos de un SVG animado
        } else if (args[i] == L"--click" && i + 1 < args.size()) {
            VectorRegion::Click click;  // con --play: pulsa en el punto X,Y de la imagen al llegar al segundo S
            if (swscanf_s(args[++i].c_str(), L"%lf,%lf,%lf", &click.time, &click.x, &click.y) == 3)
                dumpClicks_.push_back(click);
        } else if (args[i] == L"--progressive") {
            dumpProgressive_ = true;  // --dump tras subir los tiles por el bucle normal (8 por fotograma)
        } else if (args[i] == L"--show-ui") {
            showUi_ = true;  // --dump con la interfaz visible
        } else if (args[i] == L"--show-info") {
            showUi_ = showInfo_ = true;
        } else if (args[i] == L"--show-help") {
            showUi_ = showHelp_ = true;
        } else if (args[i] == L"--show-fullscreen") {
            showUi_ = dumpFullscreen_ = true;  // --dump con la interfaz de pantalla completa (sin cambiar la ventana)
        } else if (args[i] == L"--theme" && i + 1 < args.size()) {
            forcedLight_ = args[++i] == L"light";  // pruebas: sin mirar el modo de Windows
        } else if (args[i] == L"--theme-switch") {
            themeSwitch_ = true;  // --dump tras cambiar al otro tema con la ventana ya dibujada, como si lo hiciera Windows
        } else if (args[i] == L"--hover" && i + 2 < args.size()) {
            // --dump con el puntero en (x, y) píxeles: resaltados, etiquetas y botones laterales.
            showUi_ = true;
            dumpHover_ = POINT{std::wcstol(args[i + 1].c_str(), nullptr, 10), std::wcstol(args[i + 2].c_str(), nullptr, 10)};
            i += 2;
        } else if (args[i] == L"--toast" && i + 1 < args.size()) {
            showUi_ = true;
            dumpToast_ = args[++i];  // --dump con un aviso emergente
        } else if (args[i] == L"--window-size" && i + 2 < args.size()) {
            dumpSize_ = {std::wcstol(args[i + 1].c_str(), nullptr, 10), std::wcstol(args[i + 2].c_str(), nullptr, 10)};  // --dump, en píxeles
            i += 2;
        } else if (args[i] == L"--show-update" && i + 1 < args.size()) {
            // --dump con la barra de actualización: available, downloading o failed (sin conectarse a nada).
            const std::wstring& phase = args[++i];
            showUi_ = canUpdate_ = autoUpdate_ = true;
            update_ = {phase == L"downloading" ? Updater::Phase::Downloading
                       : phase == L"failed"    ? Updater::Phase::Failed
                                               : Updater::Phase::Available,
                       L"9.9.9", 45, false};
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

    const auto mark = [&](const char* phase) {
        if (bench_)
            benchStartup_ += std::format("{}={:.1f} ", phase, MsSinceProcessStart());
    };
    mark("main");
    // El dispositivo D3D11 tarda 100–200 ms en el driver: se crea en paralelo con la ventana y con la
    // decodificación de la primera imagen (que mientras tanto escribe en RAM).
    auto d3d = std::async(std::launch::async, [dedicated = dedicatedGpu_] {
        VISOR_TRACE_SCOPE("CreateD3D");
        return GpuDevice::CreateD3D11(dedicated);
    });
    applyTheme();  // antes de crear la ventana: que no nazca con el otro tema
    window_.create(instance, this);
    mark("window");
    // Los botones de la app en la barra de título reciben clics; el resto de la barra arrastra la ventana.
    window_.setInteractiveTest([this](POINT p) {
        return overlay_.hitTest({float(p.x), float(p.y)}).action != UiAction::None;
    });
    // Las pruebas automáticas (--bench, --dump) no roban el foco ni se ven: ventana fuera de la pantalla y sin
    // botón en la barra de tareas, para no interrumpir a quien esté usando el equipo.
    if (bench_) {
        SetWindowLongPtrW(window_.hwnd(), GWL_EXSTYLE, GetWindowLongPtrW(window_.hwnd(), GWL_EXSTYLE) | WS_EX_TOOLWINDOW);
        SetWindowPos(window_.hwnd(), nullptr, -20000, -20000, dumpSize_.cx, dumpSize_.cy,
                     (dumpSize_.cx ? 0 : SWP_NOSIZE) | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }
    updater_.attach(window_.hwnd(), WM_APP_UPDATE);
    if (!bench_) {
        canUpdate_ = Updater::Supported();
        autoUpdate_ = canUpdate_ && Updater::Automatic();
    }
    overlay_.setDpi(GetDpiForWindow(window_.hwnd()));
    overlay_.setPinned(showUi_);
    if (showInfo_)
        overlay_.toggleInfo();
    if (showHelp_)
        overlay_.toggleHelp();
    updateLayout();
    if (!dumpToast_.empty())
        overlay_.showToast(dumpToast_, Now());
    if (dumpPath_.empty() && !bench_ && (showCommand == SW_SHOWNORMAL || showCommand == SW_SHOWDEFAULT)) {
        float imageW = 0, imageH = 0;
        if (!file.empty())
            ProbeImageSize(file, imageW, imageH);
        placeWindow(imageW, imageH);
    }
    // Visible ya, con Mica y los botones de sistema; el contenido llega con el dispositivo. El residente empieza
    // oculto; aun así se llama a ShowWindow, porque la primera vez Windows puede sustituir el modo pedido por el
    // que indicó quien lanzó el proceso.
    const bool startHidden = resident_ && file.empty();
    ShowWindow(window_.hwnd(), startHidden ? SW_HIDE : bench_ ? SW_SHOWNOACTIVATE : showCommand);
    mark("shown");
    VISOR_TRACE_MARK("WindowShown");

    cache_ = std::make_unique<ImageCache>(kStartupCacheBudget);
    display_ = queryDisplay();  // antes de decodificar: decide el formato de las imágenes HDR
    startScheduler();
    if (!file.empty())
        openFile(file);
    else
        message_ = i18n::Text(i18n::S::Hint);
    mark("open");
    createGraphics(d3d.get());
    mark("graphics");
    // La primera imagen suele estar ya decodificada: se muestra sin más. Si no, mientras llega se preparan los
    // caminos de dibujo, y se deja a medias en cuanto llega: precalentar no debe retrasarla.
    if (scheduler_->hasResults())
        onDecoded();
    if (startHidden || (!displayed_ && message_.empty()))
        renderer_->warmUp(background(), [this] { return scheduler_->hasResults(); });
    render();
    mark("first_frame");
    if (startHidden)
        enterBackground();
    if (resident_)
        MarkResident(window_.hwnd(), true);  // desde aquí acepta imágenes
    if (!dumpPath_.empty() && currentPath_.empty()) {  // --dump sin archivo: el estado vacío
        prepareOverlay(Now());
        return renderer_->renderToFile(makeScene(Now()), dumpPath_) ? 0 : 1;
    }

    MSG msg;
    auto lastTick = Clock::now();
    for (;;) {
        // Con algo que dibujar (una animación en curso o un fotograma pedido con invalidate) se procesan los
        // mensajes sin bloquear y, con la cola vacía, se dibuja; en reposo se duerme en GetMessage.
        const bool animating = this->animating();
        const bool busy = animating || dirty_;
        // Justo antes de dormir, si no queda nada que hacer, se libera la memoria pendiente (releaseMemory).
        if (!busy && releasePending_ && !PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE))
            releaseMemory();
        // Con la imagen ya en pantalla y nada pendiente: nunca compite con abrirla.
        if (!busy && !updateAsked_ && !background_ && !bench_ && !overlayModel_.loading) {
            updateAsked_ = true;
            updater_.checkIfDue();
        }
        if (busy ? !PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE) : !GetMessageW(&msg, nullptr, 0, 0)) {
            if (!busy)
                break;
            // La espera al hueco del compositor (hasta un intervalo de refresco) atiende a la cola: la entrada
            // que llega mientras tanto se procesa antes de dibujar, así que cada fotograma sale con la posición
            // más reciente del ratón en vez de con la de antes de esperar.
            if (renderer_ && !renderer_->frameReady()) {
                renderer_->waitFrame();
                continue;
            }
            const auto now = Clock::now();
            const float dt = std::chrono::duration<float>(now - lastTick).count();
            lastTick = now;
            const bool wasMoving = view_.animating();
            const bool more = view_.animate(dt);
            if (!stepWindowAnimation(Now()))
                render();
            if (wasMoving && !more)
                updateTitle();  // el zoom llegó a su destino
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
    scheduler_->setDark(!light_);
}

void App::createGraphics(GpuDevice::D3D d3d) {
    VISOR_TRACE_SCOPE("CreateGraphics");
    const HWND hwnd = window_.hwnd();
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const auto mark = [&](const char* phase) {
        if (bench_ && benchStartup_.size() < 300)
            benchStartup_ += std::format("{}={:.1f} ", phase, MsSinceProcessStart());
    };
    try {
        if (!d3d.device)
            d3d = GpuDevice::CreateD3D11(dedicatedGpu_);  // tras perder el dispositivo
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
    cache_->setBudget(CacheBudget(*gpu_, cache_->used()));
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
        dropFade();
        if (displayed_ && displayed_->info().hdr) {
            displayed_.reset();
            displayedPath_.clear();
        }
        showCurrent();
    }
    invalidate();
}

// Con `window` = false solo se reajusta la zona de la imagen a lo que ocupa la interfaz (el panel de información
// mientras desliza), sin volver a consultar la barra de título.
void App::updateLayout(bool window) {
    RECT rc{};
    GetClientRect(window_.hwnd(), &rc);
    if (rc.right <= 0 || rc.bottom <= 0)
        return;
    if (window) {
        const Window::Caption caption = dumpFullscreen_ ? Window::Caption{} : window_.caption();
        overlay_.setTitleBar(caption.height, caption.buttonsLeft, caption.inset);
        overlay_.setViewport(float(rc.right), float(rc.bottom));
    }
    // La imagen ocupa lo que queda bajo la barra de título (todo, en pantalla completa).
    const float top = overlay_.contentTop(), bottom = overlay_.contentBottom();
    const float width = overlay_.contentWidth();
    if (top != contentTop_ || bottom != contentBottom_ || width != layoutWidth_ || float(rc.bottom) != layoutHeight_) {
        contentTop_ = top;
        contentBottom_ = bottom;
        layoutWidth_ = width;
        layoutHeight_ = float(rc.bottom);
        view_.setViewport(width, std::max(1.0f, float(rc.bottom) - top - bottom));
    }
}

bool App::fading(double now) const {
    return fadeFrom_ && now - fadeStart_ < kFadeSeconds;
}

void App::dropFade() {
    fadeFrom_.reset();
    fadeDetail_ = {};
}

void App::onDeviceLost() {
    // Driver actualizado, GPU reiniciada o desconectada: se recrea todo sin cerrar la app.
    // La vista (zoom, paneo, rotación) se conserva porque viewPath_ no cambia.
    if (++deviceResets_ > 3)
        THROW_HR(DXGI_ERROR_DEVICE_REMOVED);
    scheduler_.reset();
    displayed_.reset();
    detail_ = {};
    playback_.reset();
    dropFade();
    cache_ = std::make_unique<ImageCache>(kStartupCacheBudget);
    renderer_.reset();
    gpu_.reset();
    startScheduler();
    createGraphics();
    showCurrent();
}

// El residente se oculta: como recién arrancado, pero con la ventana, el dispositivo y los shaders ya creados.
void App::enterBackground() {
    VISOR_TRACE_SCOPE("EnterBackground");
    const HWND hwnd = window_.hwnd();
    ShowWindow(hwnd, SW_HIDE);
    background_ = true;

    KillTimer(hwnd, kIdleCacheTimer);
    KillTimer(hwnd, kChromeTimer);
    scheduler_->setJobs({});
    folder_.close();
    currentPath_.clear();
    displayed_.reset();
    displayedPath_.clear();
    displayedIsPreview_ = false;
    detail_ = {};
    detailRequested_ = false;
    dropFade();
    viewPath_.clear();
    syncAnimation();
    errors_.clear();
    noPreview_.clear();
    noDetail_.clear();
    tooBigToPrefetch_.clear();
    stamps_.clear();
    prefetch_.clear();
    message_.clear();
    infoPath_.clear();
    info_ = {};
    overlay_.reset();
    updater_.cancel();
    update_ = {};
    updateAsked_ = false;
    windowAnim_.active = false;
    direction_ = 1;
    pendingSteps_ = 0;
    deviceResets_ = 0;  // un residente dura semanas: el tope es por uso, no acumulado
    navigationHeld_ = trackingMouse_ = dirty_ = overlayAnimating_ = false;
    updateTitle();

    if (!bench_) {
        // Tamaño normal e inicial para la próxima imagen. Restaurar una ventana maximizada o en pantalla completa
        // la muestra: mientras tanto, DWM no la dibuja.
        const auto cloak = [&](BOOL on) { DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &on, sizeof(on)); };
        if (window_.isFullscreen() || IsZoomed(hwnd) || IsIconic(hwnd)) {
            cloak(TRUE);
            if (window_.isFullscreen())
                window_.toggleFullscreen();
            ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            if (IsZoomed(hwnd))
                ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            ShowWindow(hwnd, SW_HIDE);
            cloak(FALSE);
        }
        const int dpi = int(GetDpiForWindow(hwnd));
        SetWindowPos(hwnd, nullptr, 0, 0, MulDiv(Window::kDefaultWidth, dpi, 96), MulDiv(Window::kDefaultHeight, dpi, 96),
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    bool ok = false;
    try {
        ok = renderer_->clear(background());
    } catch (...) {
    }
    if (!ok)
        onDeviceLost();
    trimBackground();
    SetBackgroundPriority(true);
}

// Todo lo que retiene memoria sin acortar la próxima apertura. Se repite cuando acaba la última decodificación
// que estaba en marcha al ocultarse.
void App::trimBackground() {
    HostPool::Instance().releaseIdle();
    cache_->clear();
    releaseMemory(true);
}

void App::leaveBackground() {
    VISOR_TRACE_SCOPE("LeaveBackground");
    SetBackgroundPriority(false);
    // El controlador gráfico pudo actualizarse o reiniciarse mientras estaba oculto.
    if (FAILED(gpu_->d3d()->GetDeviceRemovedReason()))
        onDeviceLost();
    const HWND hwnd = window_.hwnd();
    const std::wstring& file = request_.path;
    const int show = request_.showCommand;
    if (!bench_ && (show == SW_SHOWNORMAL || show == SW_SHOWDEFAULT)) {
        float imageW = 0, imageH = 0;
        if (!file.empty())
            ProbeImageSize(file, imageW, imageH);
        placeWindow(imageW, imageH);
    }
    if (file.empty()) {
        message_ = i18n::Text(i18n::S::Hint);
        invalidate();
    } else {
        openFile(file);  // empieza a decodificarse mientras se muestra la ventana
    }
    ShowWindow(hwnd, bench_ ? SW_SHOWNOACTIVATE : show);
    if (!bench_ && !IsIconic(hwnd))
        SetForegroundWindow(hwnd);
}

void App::openFile(const std::wstring& path) {
    VISOR_TRACE_SCOPE("OpenFile");
    imageChosen();
    openStart_ = Clock::now();
    errors_.clear();
    noPreview_.clear();
    noDetail_.clear();
    tooBigToPrefetch_.clear();
    pendingSteps_ = 0;
    // La imagen se empieza a decodificar ya; la carpeta la lista otro hilo y llega con WM_APP_FOLDER_CHANGED.
    folder_.open(path, window_.hwnd(), WM_APP_FOLDER_CHANGED);
    if (folder_.empty())
        return;
    currentPath_ = folder_.current();
    showCurrent();
}

// Si en la carpeta hay formatos que se decodifican en el proceso aislado, se lanza uno ya:
// así la primera de esas imágenes no paga el arranque del proceso.
void App::prewarmIsolation() {
    if (folder_.hasIsolated())
        HostPool::Instance().prewarm();
}

void App::openDialog() {
    ReleaseCapture();  // el botón «Abrir» deja de estar pulsado
    ++dialogs_;
    const auto leave = wil::scope_exit([this] { --dialogs_; });
    auto dialog = wil::CoCreateInstance<IFileOpenDialog>(CLSID_FileOpenDialog);
    const COMDLG_FILTERSPEC filters[] = {
        {i18n::Text(i18n::S::FilterImages), L"*.jpg;*.jpeg;*.jpe;*.jfif;*.png;*.apng;*.gif;*.webp;*.avif;*.jxl;*.heic;*.heif;*.hif;*.psd;*.psb;*.tif;*.tiff;*.bmp;*.dib;*.ico;*.jxr;*.wdp;*.dds;*.svg;*.svgz"},
        {i18n::Text(i18n::S::FilterAll), L"*.*"},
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
    if (!folder_.listed()) {
        pendingSteps_ += delta;  // se da el paso en cuanto se conozca la carpeta
        return;
    }
    const auto last = ptrdiff_t(folder_.size()) - 1;
    navigateTo(size_t(std::clamp(ptrdiff_t(folder_.index()) + delta, ptrdiff_t(0), last)));
}

// Inicio y Fin.
void App::navigateToEnd(bool last) {
    if (folder_.empty())
        return;
    direction_ = last ? -1 : 1;
    if (!folder_.listed())
        pendingSteps_ = last ? PTRDIFF_MAX / 2 : -(PTRDIFF_MAX / 2);
    else
        navigateTo(last ? folder_.size() - 1 : 0);
}

void App::navigateTo(size_t index) {
    if (folder_.empty() || index == folder_.index())
        return;
    VISOR_TRACE_SCOPE("Navigate", TraceLoggingUInt64(index, "index"));
    imageChosen();
    folder_.moveTo(index);
    currentPath_ = folder_.current();
    showCurrent();
}

// Oculto en segundo plano no se dibuja, así que nada avanzaría: una animación a medias al ocultarse (el fundido de la
// interfaz, un zoom) mantendría el bucle de mensajes girando sin fin.
bool App::animating() const {
    if (background_)
        return false;
    return view_.animating() || (renderer_ && renderer_->tilesPending()) || overlayAnimating_ || fadeFrom_ ||
           windowAnim_.active;
}

// Liberar memoria no es prioritario frente a dibujar: queda pendiente hasta que el visor no tenga nada que hacer
// (el bucle de mensajes llama a releaseMemory antes de dormir).
void App::scheduleRelease() {
    releasePending_ = true;
}

// Sin nada más que hacer (cola de mensajes vacía, sin animaciones ni decodificaciones): fuera las imágenes que ya
// no son vecinas y se devuelve al sistema la memoria que el driver retiene de las texturas liberadas (staging de
// cada decodificación, imágenes descartadas): tras pasar imágenes grandes, cientos de MB de RAM en una GPU
// integrada. Trim tarda ~0,1 ms por MB.
// Con una tecla de navegación pulsada tampoco: el hueco entre dos repeticiones no es reposo, y tras una ráfaga el
// Trim retiene la interfaz unos 100 ms. Al soltarla, WM_KEYUP despierta el bucle de mensajes y se vuelve a mirar.
// Mientras tanto scheduleJobs suelta las imágenes que se dejan atrás, y el driver reutiliza su memoria.
// Con `now`, aunque el visor esté ocupado: el sistema pide la memoria para otras aplicaciones.
void App::releaseMemory(bool now) {
    if (!now && (navigationHeld_ || animating() || (scheduler_ && !scheduler_->idle())))
        return;  // sigue pendiente: al acabar la última decodificación llega su mensaje y se vuelve a mirar
    VISOR_TRACE_SCOPE("ReleaseMemory");
    releasePending_ = false;
    const uint64_t released = cache_->releaseUnprotected();
    if (!gpu_)
        return;
    const auto start = Clock::now();
    auto guard = gpu_->lock();
    if (const auto device = wil::try_com_query<IDXGIDevice3>(gpu_->dxgi()))
        device->Trim();
    if (bench_)
        benchDetail_ += std::format("release={}MB trim={:.1f}ms ", released >> 20, MsSince(start));
}

// El usuario cambia de imagen (o abre otra): vuelve la caché y empieza otra vez la cuenta de kIdleCacheMs.
// Solo una acción del usuario en esta ventana la reactiva: ni los cambios en la carpeta ni abrir imágenes en
// otras ventanas (otros procesos).
void App::imageChosen() {
    cacheIdle_ = false;
    scheduleRelease();
    SetTimer(window_.hwnd(), kIdleCacheTimer, kIdleCacheMs, nullptr);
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
                fadeDetail_ = std::move(detail_);
                fadeTransform_ = view_.transform();
                fadeZoom_ = view_.zoom();
                fadeFrame_ = frame_ < displayed_->frameCount() ? frame_ : 0;
                fadeStart_ = Now();
            }
            VISOR_TRACE_MARK("ShowImage", TraceLoggingWideString(FileName(currentPath_).c_str(), "file"),
                             TraceLoggingBoolean(!full, "preview"));
            frame_ = 0;
            displayed_ = std::move(best);
            detail_ = {};
            playback_.reset();
            playTime_ = 0;
            playEnded_ = false;
            clicks_ = dumpClicks_;
        }
        displayedPath_ = currentPath_;
        displayedIsPreview_ = !full;
        message_.clear();
        if (viewPath_ != currentPath_) {
            const bool hadImage = !viewPath_.empty();
            view_.setImage(displayed_->width(), displayed_->height(), displayed_->info().orientation,
                           displayed_->info().vector);
            viewPath_ = currentPath_;
            if (hadImage)
                resizeWindowToImage();
        }
    } else if (error != errors_.end()) {
        displayed_.reset();
        detail_ = {};
        displayedPath_.clear();
        viewPath_.clear();
        message_ = error->second;
    }
    // Si aún no hay nada de la imagen pedida se mantiene la anterior: sin parpadeos al navegar rápido.

    if (displayed_.get() != previous) {
        frameDue_.reset();  // otra imagen: su primer fotograma empieza ahora
        syncAnimation();
    }
    scheduleJobs();
    updateTitle();
    invalidate();
    benchStep();
}

// Tamaño de ventana (con marco y barras) para ver la imagen a 1:1 si cabe, como mucho el 90 % del área de
// trabajo; si no, reducida. Con un mínimo para que la interfaz siga siendo usable.
void App::fitSize(const RECT& work, float imageW, float imageH, int& w, int& h) const {
    const HWND hwnd = window_.hwnd();
    RECT window{}, client{};
    GetWindowRect(hwnd, &window);
    GetClientRect(hwnd, &client);
    const float dpi = float(GetDpiForWindow(hwnd)) / 96.0f;
    const float workW = float(work.right - work.left), workH = float(work.bottom - work.top);
    const float frameW = float(window.right - window.left - client.right);
    const float frameH = float(window.bottom - window.top - client.bottom);
    const float chromeH = overlay_.contentTop() + overlay_.contentBottom();
    const float maxW = std::max(480 * dpi, workW * 0.9f - frameW);
    const float maxH = std::max(320 * dpi, workH * 0.9f - frameH - chromeH);
    const float scale = std::min({1.0f, maxW / imageW, maxH / imageH});
    const float areaW = std::max(imageW * scale, 480 * dpi), areaH = std::max(imageH * scale, 320 * dpi - chromeH);
    w = std::min(int(std::lround(areaW + frameW)), int(workW));
    h = std::min(int(std::lround(areaH + frameH + chromeH)), int(workH));
}

// Al pasar a otra imagen con la ventana en modo normal: la ventana solo crece, si hace falta, hasta el tamaño
// de la imagen, conservando el centro y sin salirse de la pantalla.
void App::resizeWindowToImage() {
    const HWND hwnd = window_.hwnd();
    if (bench_ || !dumpPath_.empty() || window_.isFullscreen() || IsZoomed(hwnd) || IsIconic(hwnd))
        return;
    MONITORINFO mi{sizeof(mi)};
    RECT cur{};
    GetWindowRect(hwnd, &cur);
    if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi))
        return;
    int w = 0, h = 0;
    fitSize(mi.rcWork, view_.rotatedWidth(), view_.rotatedHeight(), w, h);
    // Solo crece, cada eje por separado: la ventana no encoge para una imagen menor (menos redimensionados).
    w = std::max(w, int(cur.right - cur.left));
    h = std::max(h, int(cur.bottom - cur.top));
    if (w == cur.right - cur.left && h == cur.bottom - cur.top)
        return;
    int x = (cur.left + cur.right - w) / 2, y = (cur.top + cur.bottom - h) / 2;
    x = std::max(int(mi.rcWork.left), std::min(x, int(mi.rcWork.right) - w));
    y = std::max(int(mi.rcWork.top), std::min(y, int(mi.rcWork.bottom) - h));
    finishWindowAnimation();  // una animación en curso termina donde esté
    windowAnim_ = {cur, {x, y, x + w, y + h}, Now(), true};
}

// Panel de información en una ventana estrecha: la ventana se ensancha por igual a ambos lados (con la animación de
// resizeWindowToImage) para que la imagen conserve al menos kInfoMinArea DIP. Como al navegar, la ventana solo
// crece: al cerrar el panel conserva su tamaño y la imagen ocupa el sitio liberado.
void App::toggleInfo() {
    overlay_.toggleInfo();
    const HWND hwnd = window_.hwnd();
    MONITORINFO mi{sizeof(mi)};
    if (!overlay_.infoVisible() || bench_ || !dumpPath_.empty() || window_.isFullscreen() || IsZoomed(hwnd) || IsIconic(hwnd) ||
        !GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi)) {
        invalidate();
        return;
    }
    finishWindowAnimation();
    RECT cur{}, client{};
    GetWindowRect(hwnd, &cur);
    GetClientRect(hwnd, &client);
    constexpr float kInfoMinArea = 640;
    const float dpi = float(GetDpiForWindow(hwnd)) / 96.0f, clientW = float(client.right);
    // Objetivo fijo (no relativo al ancho actual): reabrir el panel tras cerrarlo no vuelve a ensanchar.
    const int w = cur.right - cur.left;
    const int grow = std::min(int(std::lround(kInfoMinArea * dpi - (clientW - overlay_.panelWidth()))), int(mi.rcWork.right - mi.rcWork.left) - w);
    if (grow > 0) {
        const int x = std::max(int(mi.rcWork.left), std::min(int(cur.left) - grow / 2, int(mi.rcWork.right) - w - grow));
        windowAnim_ = {cur, {x, cur.top, x + w + grow, cur.bottom}, Now(), true};
    }
    invalidate();
}

// Un paso de la animación: mueve la ventana y redimensiona los buffers a cada paso (como al arrastrar el
// borde), para que la imagen se recoloque en vez de deformarse. WM_SIZE se ignora mientras tanto.
bool App::stepWindowAnimation(double now) {
    if (!windowAnim_.active)
        return false;
    const float t = std::min(1.0f, float((now - windowAnim_.start) / 0.2));
    const float e = 1 - (1 - t) * (1 - t) * (1 - t);  // ease-out cúbico
    const auto lerp = [&](LONG a, LONG b) { return a + LONG(std::lround(float(b - a) * e)); };
    const RECT& a = windowAnim_.from;
    const RECT& b = windowAnim_.to;
    const int x = lerp(a.left, b.left), y = lerp(a.top, b.top);
    SetWindowPos(window_.hwnd(), nullptr, x, y, lerp(a.right, b.right) - x, lerp(a.bottom, b.bottom) - y,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    if (t >= 1.0f) {
        finishWindowAnimation();
        return false;
    }
    applyClientSize();
    return true;
}

void App::finishWindowAnimation() {
    if (!windowAnim_.active)
        return;
    windowAnim_.active = false;
    applyClientSize();
}

// Adapta swap chain y disposición al área cliente actual.
void App::applyClientSize() {
    if (!renderer_)
        return;
    RECT client{};
    GetClientRect(window_.hwnd(), &client);
    try {
        renderer_->resize(UINT(client.right), UINT(client.bottom));
    } catch (...) {
        onDeviceLost();
    }
    updateLayout();
    viewChanged(true);
}

// Tamaño y posición iniciales, fijados antes de mostrar la ventana (sin saltos): centrada en el área de
// trabajo y, si se conoce la primera imagen, ajustada a ella (a tamaño real (1 píxel de imagen = 1 de pantalla) si cabe, como mucho el 90 %).
void App::placeWindow(float imageW, float imageH) {
    const HWND hwnd = window_.hwnd();
    MONITORINFO mi{sizeof(mi)};
    POINT cursor{};
    GetCursorPos(&cursor);
    if (!GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY), &mi))
        return;
    // Primero a la pantalla de destino: si su DPI difiere, WM_DPICHANGED actualiza marco y barras ahora y no
    // reescala después el tamaño calculado (que rompería la correspondencia 1 píxel de imagen = 1 de pantalla).
    SetWindowPos(hwnd, nullptr, mi.rcWork.left, mi.rcWork.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    updateLayout();
    RECT window{}, client{};
    GetWindowRect(hwnd, &window);
    GetClientRect(hwnd, &client);
    int w = window.right - window.left, h = window.bottom - window.top;
    const float work[2] = {float(mi.rcWork.right - mi.rcWork.left), float(mi.rcWork.bottom - mi.rcWork.top)};
    if (imageW >= 1 && imageH >= 1)
        fitSize(mi.rcWork, imageW, imageH, w, h);
    int x = mi.rcWork.left + (int(work[0]) - w) / 2, y = mi.rcWork.top + (int(work[1]) - h) / 2;
    // Ventanas de Visor ya abiertas: en cascada, como hace Windows, para no tapar exactamente la anterior.
    const int step = GetSystemMetricsForDpi(SM_CYCAPTION, GetDpiForWindow(hwnd)) + GetSystemMetricsForDpi(SM_CYFRAME, GetDpiForWindow(hwnd));
    for (bool moved = true; moved;) {
        moved = false;
        for (HWND other = nullptr; (other = FindWindowExW(nullptr, other, L"VisorWindow", nullptr));) {
            RECT r{};
            if (other == hwnd || !IsWindowVisible(other) || IsIconic(other) || IsZoomed(other) || !GetWindowRect(other, &r))
                continue;
            if (std::abs(r.left - x) < step / 2 && std::abs(r.top - y) < step / 2) {
                x += step;
                y += step;
                moved = true;
            }
        }
    }
    if (x + w > mi.rcWork.right || y + h > mi.rcWork.bottom) {  // se sale: vuelve a empezar la cascada
        x = mi.rcWork.left + step;
        y = mi.rcWork.top + step;
    }
    SetWindowPos(hwnd, nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
}

// Tamaño (con la orientación aplicada) de la imagen a abrir, leyendo solo la cabecera. Solo formatos que se
// decodifican en el propio proceso: los demás no justifican retrasar la aparición de la ventana.
static bool ProbeImageSize(const std::wstring& path, float& width, float& height) {
    const std::wstring ext = std::filesystem::path(path).extension().wstring();
    bool cheap = false;
    for (const wchar_t* known : {L".jpg", L".jpeg", L".jpe", L".jfif", L".png", L".apng", L".gif", L".webp", L".avif", L".jxl"})
        cheap |= _wcsicmp(ext.c_str(), known) == 0;
    if (!cheap)
        return false;
    try {
        MappedFile file;
        auto decoder = file.open(path) ? CreateDecoder(file.bytes(), nullptr) : nullptr;
        ImageInfo info;
        if (!decoder || !SafeReadInfo(*decoder, info) || !info.width || !info.height)
            return false;
        const bool swap = info.orientation >= 5;
        width = float(swap ? info.height : info.width);
        height = float(swap ? info.width : info.height);
        return true;
    } catch (...) {
        return false;
    }
}

// La versión reducida basta mientras no se amplíe por encima de su resolución (con la vista ajustada, nunca).
bool App::previewSuffices(const GpuImage& preview) const {
    return preview.pixelRatio() * 1.001f >= view_.targetZoom();
}

// La imagen actual ya se ve tal como debe: completa, o reducida que basta para el zoom actual.
bool App::displaySettled() const {
    return displayed_ && displayedPath_ == currentPath_ && (!displayedIsPreview_ || previewSuffices(*displayed_));
}

// La zona visible de una imagen vectorial, al zoom de destino, si lo que hay dibujado no la cubre píxel a píxel. Con un
// margen alrededor para que al desplazarse un poco no haga falta otra, y cuadrada con los píxeles de la pantalla.
// Con una tecla de navegación pulsada no se pide: la imagen está de paso.
std::optional<VectorRegion> App::missingDetail() const {
    if (navigationHeld_ || !displayed_ || !displayed_->info().vector || displayedPath_ != currentPath_ ||
        viewPath_ != currentPath_ || noDetail_.contains(currentPath_))
        return {};
    // En una animación en marcha, el próximo fotograma sale siempre con la vista del momento en el que se pide.
    if (playback_ && !playback_->wanted)
        return {};
    using Matrix = D2D1::Matrix3x2F;
    const auto map = [](const Matrix& matrix, const D2D1_RECT_F& r) {  // giros de 90°: sigue siendo un rectángulo
        const auto a = matrix.TransformPoint({r.left, r.top}), b = matrix.TransformPoint({r.right, r.bottom});
        return D2D1::RectF(std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x), std::max(a.y, b.y));
    };
    constexpr float kTolerance = 0.1f;  // píxeles: el error de las coordenadas en coma flotante
    const D2D1_MATRIX_3X2_F target = view_.targetTransform();
    const Matrix toScreen = *Matrix::ReinterpretBaseType(&target);
    Matrix toImage = toScreen;
    const float zoom = view_.targetZoom(), width = float(displayed_->width()), height = float(displayed_->height());
    if (!toImage.Invert())
        return {};
    const D2D1_RECT_F exact = map(toScreen, D2D1::RectF(0, 0, width, height));
    const D2D1_RECT_F image = D2D1::RectF(std::floor(exact.left + kTolerance), std::floor(exact.top + kTolerance),
                                          std::ceil(exact.right - kTolerance), std::ceil(exact.bottom - kTolerance));
    const D2D1_SIZE_F view = view_.viewport();
    const auto inView = [&](float marginX, float marginY) {
        return D2D1::RectF(std::max(image.left, -marginX), std::max(image.top, -marginY),
                           std::min(image.right, std::ceil(view.width) + marginX), std::min(image.bottom, std::ceil(view.height) + marginY));
    };
    const D2D1_RECT_F visible = inView(0, 0);
    if (visible.right <= visible.left || visible.bottom <= visible.top)
        return {};
    // La imagen entera ya está a esa escala (pantalla completa), o lo está el detalle que hay.
    if (!playback_ && playTime_ == 0 && std::abs(displayed_->pixelRatio() - zoom) * std::max(width, height) < kTolerance)
        return {};
    if (!playback_ && detail_.image && detail_.zoom == zoom) {
        const D2D1_RECT_F have = map(toScreen, detail_.rect);
        const auto aligned = [&](float v) { return std::abs(v - std::round(v)) < kTolerance; };
        if (have.left < visible.left + kTolerance && have.top < visible.top + kTolerance &&
            have.right > visible.right - kTolerance && have.bottom > visible.bottom - kTolerance && aligned(have.left) && aligned(have.top))
            return {};
    }
    const D2D1_RECT_F source = map(toImage, inView(std::round(view.width / 8), std::round(view.height / 8)));
    VectorRegion region;
    region.x = source.left;
    region.y = source.top;
    region.scaleX = region.scaleY = zoom;
    region.width = uint32_t(std::max(1L, std::lround((source.right - source.left) * zoom)));
    region.height = uint32_t(std::max(1L, std::lround((source.bottom - source.top) * zoom)));
    region.time = playback_ ? *playback_->wanted : playTime_;
    region.clicks = clicks_;
    // Si es justo la que hay, no se puede afinar más (coordenadas enormes): no se pide sin fin.
    if (detail_.image && region == detailRegion_)
        return {};
    return region;
}

// Tamaño de la pantalla de la ventana: las imágenes se reducen hasta lo que aún basta a pantalla completa.
SIZE App::screenSize() const {
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(MonitorFromWindow(window_.hwnd(), MONITOR_DEFAULTTONEAREST), &mi))
        return {1920, 1080};
    return {mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top};
}

void App::scheduleJobs() {
    bool overBudget = false;
    if (gpu_)
        cache_->setBudget(CacheBudget(*gpu_, cache_->used(), &overBudget));
    std::vector<DecodeJob> jobs;
    std::vector<std::wstring> keep{currentPath_};
    // Lo normal es la versión reducida a tamaño de pantalla (Preview): mucha menos memoria y, con la vista
    // ajustada, el mismo aspecto. La completa solo al ampliar por encima de su resolución, o si no hay reducida.
    // La reducida se mantiene aunque la completa haya fallado: en imágenes mayores que el límite de textura es lo
    // único que se puede mostrar.
    const SIZE screen = screenSize();
    const auto full = cache_->full(currentPath_);
    const auto preview = full ? nullptr : cache_->preview(currentPath_);
    if (!full && !errors_.contains(currentPath_)) {
        if (!preview && !noPreview_.contains(currentPath_))
            jobs.push_back({currentPath_, DecodeKind::Preview, 0, UINT(screen.cx), UINT(screen.cy)});
        else if (!preview || !previewSuffices(*preview))
            jobs.push_back({currentPath_, DecodeKind::Full, 1, UINT(screen.cx), UINT(screen.cy)});
    }
    // Vectorial: además de entera al tamaño de la pantalla, la zona visible a la escala exacta a la que se ve. De una en
    // una: la que esté en marcha se deja terminar aunque la vista haya cambiado (cancelarla cuesta un proceso) y al
    // llegar se vuelve a mirar qué falta.
    std::vector<std::wstring> keepRunning;
    detailRequested_ = false;
    if (full && full->info().vector) {
        keepRunning.push_back(currentPath_);
        if (const auto region = missingDetail()) {
            DecodeJob job{currentPath_, DecodeKind::Detail, 1};
            job.region = *region;
            jobs.push_back(std::move(job));
            detailRequested_ = true;
            if (playback_ && playback_->asked == Clock::time_point{})
                playback_->asked = Clock::now();
        }
    }
    // Prefetch por orden de utilidad: ±1 y ±2 y después +3/+4 en la dirección en que se navega y -3/-4 en la otra;
    // nunca más de ±4. Las vecinas se guardan reducidas a la pantalla, así que ±4 cabe en menos memoria que ±2 a
    // resolución completa (medido con imágenes de 15–38 MP: 233–305 MB frente a 470–484 MB) y no falla desde
    // ~100 ms por paso; con ±2 fallaban casi todos los pasos a ese ritmo. Dos por detrás antes de +3/+4: con una
    // sola, al volver fallaban 5 de cada 6 pasos. Solo mientras quepa en el presupuesto de la caché (una vecina
    // aún sin decodificar se estima del tamaño de la actual) y cuando la actual ya está lista, para que no
    // compita con ella por CPU, ancho de banda y GPU.
    // Con la caché en reposo (cacheIdle_) no se precarga nada.
    const bool currentDone =
        (full || (preview && previewSuffices(*preview)) || errors_.contains(currentPath_)) && !cacheIdle_;
    // Una vecina se guarda reducida: como mucho, del orden de la pantalla.
    const uint64_t screenBytes = uint64_t(screen.cx) * screen.cy * 8;
    const auto shown = full ? full : preview;
    const uint64_t estimate = shown ? std::min(shown->bytes(), screenBytes) : screenBytes;
    uint64_t planned = shown ? shown->bytes() : 0;
    int priority = 2;
    prefetch_.clear();
    // Al navegar deprisa la actual casi nunca está lista: no se empiezan precargas, pero las que ya estaban en
    // marcha hacia donde se avanza se dejan terminar. Son las de los próximos pasos: cancelarlas obligaba a
    // decodificarlas otra vez desde cero (un 40 % del trabajo de una ráfaga se perdía así).
    for (const int offset : {1, -1, 2, -2, 3, 4, -3, -4}) {
        const ptrdiff_t i = ptrdiff_t(folder_.index()) + direction_ * offset;
        if (cacheIdle_ || folder_.empty() || i < 0 || i >= ptrdiff_t(folder_.size()))
            continue;
        const std::wstring& path = folder_.at(size_t(i));
        const auto cachedFull = cache_->full(path);
        if (cachedFull && cachedFull->tiled())
            continue;  // una imagen teselada (~1 GB de RAM) solo se protege mientras es la actual
        const auto cached = cachedFull ? cachedFull : cache_->preview(path);
        planned += cached ? cached->bytes() : estimate;
        if (planned > cache_->budget())
            break;
        keep.push_back(path);
        if (!currentDone) {
            if (offset > 0)
                keepRunning.push_back(path);
            continue;
        }
        if (!cached && !errors_.contains(path) && !tooBigToPrefetch_.contains(path)) {
            const DecodeKind kind = noPreview_.contains(path) ? DecodeKind::Full : DecodeKind::Preview;
            jobs.push_back({path, kind, priority++, UINT(screen.cx), UINT(screen.cy), true});
            prefetch_.push_back(path);
        }
    }
    cache_->setProtected(std::move(keep));
    if (navigationHeld_)
        cache_->releaseUnprotected();
    // Otras aplicaciones necesitan la memoria (el sistema ha bajado el presupuesto por debajo de lo que se usa):
    // se libera ya, aunque se esté navegando.
    if (overBudget)
        releaseMemory(true);
    scheduler_->setJobs(std::move(jobs), keepRunning);
}

void App::onDecoded() {
    if (background_) {  // lo que quedaba en marcha al ocultarse
        scheduler_->takeResults();
        if (scheduler_->idle())
            trimBackground();
        return;
    }
    auto results = scheduler_->takeResults();
    if (results.empty()) {
        scheduleRelease();
        return;  // solo avisa de que el planificador se ha quedado sin trabajo
    }
    bool onlyFrames = true;  // de una animación en marcha: saldrán a su hora, y no cambia nada más
    for (auto& out : results) {
        if (out.info.hdr && out.hdrMode != display_.hdr)
            continue;  // decodificada para la otra pantalla: se vuelve a pedir
        const bool otherTheme = out.info.themed && out.dark == light_;
        if (out.kind == DecodeKind::Detail) {
            detailRequested_ = false;
            if (!out.error.empty()) {
                noDetail_.insert(out.path);
            } else if (!otherTheme && displayed_ && displayedPath_ == out.path && (!playback_ || playback_->wanted == out.region.time)) {
                try {
                    ImageInfo info = out.info;
                    info.width = out.region.width;
                    info.height = out.region.height;
                    const float zoom = float(out.region.scaleX);
                    Detail detail{std::make_shared<GpuImage>(*gpu_, out.frames, info),
                                  D2D1::RectF(float(out.region.x), float(out.region.y), float(out.region.x + out.region.width / out.region.scaleX),
                                              float(out.region.y + out.region.height / out.region.scaleY)),
                                  zoom};
                    if (playback_) {
                        const double cost = MsSince(playback_->asked) / 1000;
                        playback_->cost = std::max(cost, (playback_->cost * 3 + cost) / 4);  // un pico se olvida poco a poco
                        playback_->next = std::move(detail);
                        playback_->nextRegion = out.region;
                        // Un clic que aún no ha llegado puede volver a ponerla en marcha.
                        playback_->ends = !out.keepsMoving && out.region.clicks.size() == clicks_.size() &&
                                          (clicks_.empty() || clicks_.back().time <= out.region.time);
                        playback_->wanted.reset();
                        frameDue_ = playback_->start + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(out.region.time));
                        frameTimer_->start(*frameDue_);
                        continue;
                    }
                    detail_ = std::move(detail);
                    detailRegion_ = out.region;
                } catch (...) {
                    noDetail_.insert(out.path);
                }
            }
            onlyFrames = false;
            continue;
        }
        onlyFrames = false;
        if (otherTheme)
            continue;
        stamps_[out.path] = StampOf(out.path);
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
            // Una completa que falla sin vista previa (la pedida se hizo completa al no poder reducirse): ya no llegará
            // ninguna, y --dump no debe esperarla.
            if (out.kind == DecodeKind::Full && !cache_->preview(out.path))
                noPreview_.insert(out.path);
            errors_[out.path] = std::move(out.error);
            continue;
        }
        if (cacheIdle_ && out.path != currentPath_)
            continue;  // precarga que llega con la caché ya en reposo
        try {
            VISOR_TRACE_SCOPE("Upload", TraceLoggingWideString(FileName(out.path).c_str(), "file"),
                              TraceLoggingBoolean(out.kind == DecodeKind::Preview, "preview"));
            const auto uploadStart = Clock::now();
            cache_->put(out.path, out.kind == DecodeKind::Preview,
                        out.tiled ? std::make_shared<GpuImage>(*gpu_, std::move(out.tiled), out.info)
                                  : std::make_shared<GpuImage>(*gpu_, out.frames, out.info));
            if (benchPhase_ == 9 && out.path == currentPath_)
                benchDetail_ += std::format("{}: decode={:.0f} at={:.0f}; ", out.kind == DecodeKind::Preview ? "preview" : "full", out.ms, MsSince(burstStart_));
            if (bench_ && out.path == currentPath_ && benchPhase_ == 0)
                benchDetail_ += std::format("{}: decode={:.1f} upload={:.1f} at={:.1f}; ",
                                            out.kind == DecodeKind::Preview ? "preview" : "full", out.ms,
                                            MsSince(uploadStart), MsSince(openStart_));
        } catch (...) {
            if (out.kind == DecodeKind::Full)
                errors_[out.path] = i18n::Text(i18n::S::UploadFailed);
        }
    }
    if (gpu_) {
        // Las copias a la GPU empiezan ya: si no, se acumulan y las paga el próximo fotograma.
        auto guard = gpu_->lock();
        gpu_->context()->Flush();
    }
    if (onlyFrames)
        return;
    scheduleRelease();
    showCurrent();
}

// Primera lista de la carpeta: la imagen abierta ya está en marcha; faltan sus vecinas y los pasos ya pedidos.
void App::onFolderListed() {
    infoPath_.clear();  // «posición de total»
    prewarmIsolation();
    if (const ptrdiff_t steps = std::exchange(pendingSteps_, 0)) {
        const auto last = ptrdiff_t(folder_.size()) - 1;
        navigateTo(size_t(std::clamp(ptrdiff_t(folder_.index()) + steps, ptrdiff_t(0), last)));
    }
    scheduleJobs();
    invalidate();
    benchStep();
}

void App::onFolderChanged() {
    const bool first = !folder_.listed();
    const size_t size = folder_.size(), index = folder_.index();
    if (!folder_.update())
        return;  // ya recogida con un aviso anterior
    if (first && !folder_.empty() && folder_.current() == currentPath_)
        return onFolderListed();
    VISOR_TRACE_SCOPE("FolderChanged");
    if (folder_.size() != size || folder_.index() != index)
        infoPath_.clear();
    // Imágenes modificadas en disco desde que se decodificaron (o que fallaron): se olvidan para recargarlas.
    // De las que ya no están en la caché no hay nada que recargar, y no se consulta el disco.
    for (auto it = stamps_.begin(); it != stamps_.end();) {
        const std::wstring& path = it->first;
        const bool inUse = cache_->contains(path) || errors_.contains(path) || tooBigToPrefetch_.contains(path);
        if (inUse && StampOf(path) == it->second) {
            ++it;
            continue;
        }
        if (inUse) {
            cache_->remove(path);
            if (path == viewPath_)
                viewPath_.clear();  // puede cambiar de tamaño: se reajusta la vista
            if (path == infoPath_)
                infoPath_.clear();
        }
        errors_.erase(path);
        noPreview_.erase(path);
        noDetail_.erase(path);
        tooBigToPrefetch_.erase(path);
        it = stamps_.erase(it);
    }
    showFolderCurrent();
    prewarmIsolation();
}

// La imagen de la posición actual de la carpeta, que ha podido cambiar.
void App::showFolderCurrent() {
    if (folder_.empty()) {
        currentPath_.clear();
        displayed_.reset();
        detail_ = {};
        playback_.reset();
        message_ = i18n::Text(i18n::S::Hint);
        updateTitle();
        invalidate();
        return;
    }
    currentPath_ = folder_.current();
    showCurrent();
}

// Pide un fotograma. No se dibuja aquí: el bucle de mensajes lo hace una sola vez cuando la cola se vacía, de modo
// que varios cambios seguidos (ratón, teclas, resultados de decodificación) cuestan un fotograma y no uno cada uno,
// y ninguno retiene la cola esperando al compositor. Dentro de un bucle modal (arrastrar el borde, un menú, un
// diálogo) el bucle propio no corre, y en las pruebas se mide el dibujo: ahí se dibuja ya.
void App::invalidate() {
    if (background_)
        return;
    if (bench_ || modal_ || dialogs_ > 0)
        render();
    else
        dirty_ = true;
}

void App::render() {
    dirty_ = false;
    if (background_)
        return;
    // El fundido caducado se suelta aquí, y este fotograma ya sale limpio: el bucle de mensajes sigue
    // dibujando mientras haya fadeFrom_, así que el último fotograma nunca queda a medio fundir.
    const double now = Now();
    if (fadeFrom_ && !fading(now))
        dropFade();
    // Sin nada que mostrar todavía (primera carga en curso) no se encola un frame vacío.
    if (!renderer_ || (!displayed_ && message_.empty()))
        return;
    updateLayout();
    prepareOverlay(now);
    updateLayout(false);  // el panel de información desliza: la imagen cede su espacio fotograma a fotograma
    if (!detailRequested_ && missingDetail())
        scheduleJobs();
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
    m.fullscreen = window_.isFullscreen() || dumpFullscreen_;
    if (dumpHover_)
        overlay_.onMouseMove({float(dumpHover_->x), float(dumpHover_->y)}, now);
    m.title = FileName(currentPath_);
    // Formato y tamaño están en el panel de información; abajo solo queda el error, si lo hay.
    const auto error = errors_.find(currentPath_);
    m.details = error != errors_.end() ? error->second : std::wstring();
    m.zoom = describe(false, true);
    m.loading = !currentPath_.empty() && !errors_.contains(currentPath_) &&
                !displaySettled();

    // Control de zoom: 100 % en el centro.
    m.zoomT = ZoomToSlider(view_.targetZoom(), view_.minZoom(), ViewState::MaxZoom());
    m.zoom100T = 0.5f;
    m.canNavigate[0] = folder_.index() > 0;
    m.canNavigate[1] = folder_.index() + 1 < folder_.size();

    if (overlay_.infoVisible()) {
        // Otra imagen, o la actual acaba de llegar (formato, dimensiones y datos de cámara se leen con ella).
        if (infoPath_ != currentPath_ || (displayed_ && displayedPath_ == currentPath_ && !info_.exifRead))
            buildInfo();
    }
    m.info = overlay_.infoVisible() ? &info_ : nullptr;

    using Phase = Updater::Phase;
    m.canUpdate = canUpdate_;
    m.autoUpdate = autoUpdate_;
    m.notice.clear();
    m.noticeButton.clear();
    m.noticeProgress = update_.phase == Phase::Downloading ? float(update_.percent) / 100 : -1;
    m.noticeError = update_.phase == Phase::Failed;
    if (update_.phase == Phase::Available) {
        m.notice = i18n::Format(i18n::S::UpdateAvailable, update_.version);
        m.noticeButton = i18n::Text(i18n::S::UpdateInstall);
        m.noticeDismiss = i18n::Text(i18n::S::UpdateSkip);
    } else if (update_.phase == Phase::Downloading) {
        m.notice = i18n::Format(i18n::S::UpdateDownloading, update_.version, update_.percent);
        m.noticeDismiss = i18n::Text(i18n::S::SetupCancel);
    } else if (update_.phase == Phase::Ready || update_.phase == Phase::Installing) {
        m.notice = i18n::Text(i18n::S::SetupInstalling);
        m.noticeDismiss = i18n::Text(i18n::S::SetupClose);
    } else if (update_.phase == Phase::Failed) {
        m.notice = i18n::Text(i18n::S::UpdateFailed);
        m.noticeButton = i18n::Text(i18n::S::UpdateOpenPage);
        m.noticeDismiss = i18n::Text(i18n::S::SetupClose);
    }
    overlayAnimating_ = overlay_.update(m, now);
}

// Datos del panel de información: archivo, imagen y, si hay, EXIF de la cámara.
void App::buildInfo() {
    infoPath_ = currentPath_;
    info_ = {};
    if (currentPath_.empty())
        return;
    if (folder_.listed())
        info_.position = i18n::Format(i18n::S::PositionOf, folder_.index() + 1, folder_.size());
    auto& rows = info_.file;
    if (displayed_ && displayedPath_ == currentPath_) {
        const auto& info = displayed_->info();
        const bool swap = info.orientation >= 5;
        const uint32_t w = swap ? info.height : info.width, h = swap ? info.width : info.height;
        std::wstring format = info.format;
        if (info.hdr)
            format += L" · HDR → SDR";
        if (displayed_->frameCount() > 1)
            format += L" · " + i18n::Format(i18n::S::Frames, displayed_->frameCount());
        if (displayed_->tiled())
            format += std::wstring(L" · ") + i18n::Text(i18n::S::Tiled);
        rows.push_back({L"", i18n::Text(i18n::S::RowFormat), format});
        rows.push_back({L"", i18n::Text(i18n::S::RowDimensions), info.vector ? std::format(L"{} × {} px", w, h)
                                                                               : std::format(L"{} × {} px · {:.1f} MP", w, h, double(w) * h / 1e6)});
    }
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (GetFileAttributesExW(currentPath_.c_str(), GetFileExInfoStandard, &attributes)) {
        const double bytes = double((uint64_t(attributes.nFileSizeHigh) << 32) | attributes.nFileSizeLow);
        rows.push_back({L"", i18n::Text(i18n::S::RowSize), bytes >= 1 << 20 ? std::format(L"{:.1f} MB", bytes / (1 << 20))
                                                                 : std::format(L"{:.0f} KB", bytes / 1024)});
        SYSTEMTIME utc{}, local{};
        if (FileTimeToSystemTime(&attributes.ftLastWriteTime, &utc) && SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local))
            rows.push_back({L"", i18n::Text(i18n::S::RowModified), FormatDateTime(local)});
    }
    if (const size_t slash = currentPath_.find_last_of(L"\\/"); slash != std::wstring::npos) {
        // Rutas largas: unidad y las dos últimas carpetas («C:\…\Fotos\2024»).
        std::wstring folder = currentPath_.substr(0, slash);
        const size_t first = folder.find_first_of(L"\\/"), last2 = folder.find_last_of(L"\\/", folder.find_last_of(L"\\/") - 1);
        if (first != std::wstring::npos && last2 != std::wstring::npos && last2 > first && folder.size() > 40)
            folder = folder.substr(0, first + 1) + L"…" + folder.substr(last2);
        rows.push_back({L"", i18n::Text(i18n::S::RowFolder), folder});
    }
    info_.exifRead = displayed_ && displayedPath_ == currentPath_;

    MappedFile file;
    ExifSummary exif;
    if (!file.open(currentPath_) || !SafeFindExif(file.bytes(), exif))
        return;
    std::string camera = exif.model;
    if (!exif.make.empty() && exif.model.rfind(exif.make, 0) != 0)
        camera = exif.make + " " + exif.model;
    info_.camera = Widen(camera);
    info_.lens = Widen(exif.lens);
    if (exif.dateTaken.size() >= 16)  // "AAAA:MM:DD HH:MM:SS"
        info_.shot.push_back({L"", i18n::Text(i18n::S::RowDateTaken),
                              Widen(exif.dateTaken.substr(8, 2) + "/" + exif.dateTaken.substr(5, 2) + "/" + exif.dateTaken.substr(0, 4) +
                                    " " + exif.dateTaken.substr(11, 5))});
    auto& chips = info_.exposure;
    if (exif.exposure > 0)
        chips.push_back(exif.exposure < 1 ? std::format(L"1/{:.0f} s", 1 / exif.exposure) : std::format(L"{:g} s", exif.exposure));
    if (exif.fNumber > 0)
        chips.push_back(std::format(L"f/{:.1f}", exif.fNumber));
    if (exif.iso > 0)
        chips.push_back(std::format(L"ISO {}", exif.iso));
    if (exif.focal > 0)
        chips.push_back(std::format(L"{:g} mm", exif.focal));
}

void App::performAction(const Overlay::Hit& hit) {
    switch (hit.action) {
    case UiAction::Previous: navigate(-1); break;
    case UiAction::Next: navigate(+1); break;
    case UiAction::RotateRight: view_.rotate(1); viewChanged(); break;
    case UiAction::FitToggle: view_.toggleFitActual(); viewChanged(); break;
    case UiAction::Info: toggleInfo(); break;
    case UiAction::Fullscreen: window_.toggleFullscreen(); invalidate(); break;
    case UiAction::Open: openDialog(); break;
    case UiAction::Update:
        if (update_.phase == Updater::Phase::Failed) {  // la página de la última release, para hacerlo a mano
            ShellExecuteW(window_.hwnd(), L"open", Updater::DownloadPage(), nullptr, nullptr, SW_SHOWNORMAL);
            updater_.cancel();
        } else {
            updater_.download();
        }
        onUpdateChanged();
        break;
    case UiAction::DismissUpdate:
        update_.phase == Updater::Phase::Available ? updater_.skip() : updater_.cancel();
        onUpdateChanged();
        break;
    case UiAction::AutoUpdate:
        autoUpdate_ = !autoUpdate_;
        Updater::SetAutomatic(autoUpdate_);
        invalidate();
        break;
    case UiAction::CheckUpdate:
        updater_.checkNow();
        onUpdateChanged();
        break;
    case UiAction::ZoomSlider:
    case UiAction::Count:
    case UiAction::None: break;
    }
}

// Nuevo estado de la actualización. La consulta automática solo se nota si encuentra algo.
void App::onUpdateChanged() {
    using Phase = Updater::Phase;
    const Phase before = update_.phase;
    update_ = updater_.status();
    if (update_.phase == Phase::Ready) {
        updater_.install(currentPath_);
        update_ = updater_.status();
    }
    if (update_.manual && update_.phase != before) {
        if (update_.phase == Phase::Checking)
            overlay_.showToast(i18n::Text(i18n::S::UpdateChecking), Now());
        else if (update_.phase == Phase::UpToDate)
            overlay_.showToast(i18n::Text(i18n::S::UpdateNone), Now());
        else if (update_.phase == Phase::CheckFailed)
            overlay_.showToast(i18n::Text(i18n::S::UpdateCheckFailed), Now());
        else if (update_.phase == Phase::Available && overlay_.helpVisible())
            overlay_.toggleHelp();  // tapa la barra que lo anuncia
    }
    invalidate();
}

// Arrastre del control de zoom: la posición del ratón fija el zoom (con imán en el 100 %).
void App::dragZoomSlider(float x) {
    const float lo = view_.minZoom(), hi = ViewState::MaxZoom();
    float t = overlay_.zoomFraction(x);
    if (std::abs(t - 0.5f) < 0.015f)
        t = 0.5f;
    view_.zoomCentered(SliderToZoom(t, lo, hi) / view_.targetZoom());
    viewChanged();
}

// A la papelera (recuperable). Sin FOF_NOCONFIRMATION: si la unidad no tiene papelera, Windows
// pregunta antes de borrar definitivamente. FOFX_ADDUNDORECORD permite deshacerlo con Ctrl+Z en el Explorador.
void App::deleteCurrent() {
    if (currentPath_.empty())
        return;
    const std::wstring path = currentPath_;
    ++dialogs_;
    const auto leave = wil::scope_exit([this] { --dialogs_; });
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
        overlay_.showToast(i18n::Text(i18n::S::TrashFailed), Now());
        invalidate();
        return;
    }
    overlay_.showToast(i18n::Format(i18n::S::Trashed, FileName(path)), Now());
    imageChosen();  // la siguiente ocupa su lugar
    cache_->remove(path);
    stamps_.erase(path);
    folder_.removeCurrent();
    showFolderCurrent();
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
    if (displayed_ && detail_.image)
        scene.detail = &detail_;
    scene.top = contentTop_;
    scene.bottom = contentBottom_;
    if (renderer_ && layoutWidth_ > 0 && layoutWidth_ < float(renderer_->width()))
        scene.right = layoutWidth_;  // el panel de información ocupa el resto
    if (displayed_ && displayed_->hdrPixels())
        scene.contentPeakNits = displayed_->info().peakNits;
    if (fadeFrom_ && fading(now)) {
        const float t = std::clamp(float((now - fadeStart_) / kFadeSeconds), 0.0f, 1.0f);
        scene.fade = t * t * (3 - 2 * t);  // smoothstep
        scene.fadeFrom = fadeFrom_.get();
        scene.fadeFrame = fadeFrame_;
        scene.fadeTransform = fadeTransform_ * offset;
        scene.fadeZoom = fadeZoom_;
        if (fadeDetail_.image)
            scene.fadeDetail = &fadeDetail_;
        if (fadeFrom_->hdrPixels())
            scene.contentPeakNits = std::max(scene.contentPeakNits, fadeFrom_->info().peakNits);
    }
    if (!currentPath_.empty())
        scene.message = message_;
    scene.background = background();
    scene.light = light_;
    return scene;
}

// Programa el siguiente fotograma de la animación en pantalla (o detiene el temporizador).
void App::syncAnimation() {
    if (displayed_ && displayed_->info().vector) {
        const bool plays = displayed_->info().animated && displayedPath_ == currentPath_ && !playEnded_ &&
                           !IsIconic(window_.hwnd()) && (!bench_ || playSeconds_ > playTime_);
        if (!plays) {
            playback_.reset();
        } else if (!playback_) {
            if (!frameTimer_)
                frameTimer_.emplace(window_.hwnd(), WM_APP_NEXT_FRAME);
            playback_.emplace();
            playback_->start = Clock::now() - std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(playTime_));
            DWM_TIMING_INFO timing{sizeof(timing)};
            LARGE_INTEGER frequency;
            QueryPerformanceFrequency(&frequency);
            if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &timing)))
                playback_->period = double(timing.qpcRefreshPeriod) / double(frequency.QuadPart);
            askNextFrame();
            if (bench_) {
                playShown_ = {Now(), playTime_};
                if (dumpZoom_ > 0)
                    view_.setZoomImmediately(dumpZoom_);
            }
        }
        return;
    }
    playback_.reset();
    if (!displayed_ || displayed_->frameCount() < 2 || IsIconic(window_.hwnd())) {
        frameDue_.reset();
        if (frameTimer_)
            frameTimer_->stop();
        return;
    }
    if (frameDue_)
        return;  // ya está en marcha: cambiar el tamaño de la ventana no la detiene
    if (!frameTimer_)
        frameTimer_.emplace(window_.hwnd(), WM_APP_NEXT_FRAME);
    frameDue_ = Clock::now() + std::chrono::milliseconds(displayed_->frameDelay(frame_ % displayed_->frameCount()));
    frameTimer_->start(*frameDue_);
}

// Cada fotograma cuenta desde la hora a la que tocaba el anterior, no desde que se dibujó: los retrasos no se
// acumulan y, si la interfaz se detuvo un momento, se saltan los que ya han pasado.
void App::onAnimationTick() {
    if (playback_)
        return showNextFrame();
    if (!frameDue_ || !displayed_ || displayed_->frameCount() < 2)
        return;
    const auto now = Clock::now();
    if (now >= *frameDue_) {
        VISOR_TRACE_MARK("AnimationTick");
        while (now >= *frameDue_) {
            frame_ = (frame_ + 1) % displayed_->frameCount();
            *frameDue_ += std::chrono::milliseconds(std::max(1u, displayed_->frameDelay(frame_)));
        }
        invalidate();
    }
    frameTimer_->start(*frameDue_);
}

// Elige el momento del próximo fotograma de un SVG animado: el primer refresco de la pantalla para el que dará tiempo a
// dibujarlo. Los pasos son de refrescos enteros, para que el movimiento sea regular.
void App::askNextFrame() {
    playback_->asked = {};
    const double now = std::chrono::duration<double>(Clock::now() - playback_->start).count();
    const double ready = now + playback_->cost, period = playback_->period;
    playback_->wanted = period > 0 ? playTime_ + std::max(1.0, std::ceil((ready - playTime_) / period)) * period : ready;
}

void App::showNextFrame() {
    if (!playback_->next.image || !frameDue_)
        return;
    if (Clock::now() < *frameDue_) {
        frameTimer_->start(*frameDue_);
        return;
    }
    VISOR_TRACE_MARK("AnimationTick");
    frameDue_.reset();
    detail_ = std::exchange(playback_->next, {});
    detailRegion_ = playback_->nextRegion;
    playTime_ = detailRegion_.time;
    playEnded_ = playback_->ends;
    if (playSeconds_ > 0)
        playShown_.insert(playShown_.end(), {Now(), playTime_});
    if (playEnded_ || (bench_ && playTime_ >= playSeconds_))
        playback_.reset();
    else
        askNextFrame();
    scheduleJobs();
    invalidate();
    if (!playback_)
        benchStep();
}

// Hay animaciones que esperan un clic en un elemento de la imagen. Si no era en ninguno, no cambia nada.
void App::clickImage(POINT p) {
    if (!displayed_ || !displayed_->info().animated || !displayed_->info().vector || displayedPath_ != currentPath_)
        return;
    const D2D1_MATRIX_3X2_F transform = view_.transform();
    D2D1::Matrix3x2F toImage = *D2D1::Matrix3x2F::ReinterpretBaseType(&transform);
    if (!toImage.Invert())
        return;
    const auto at = toImage.TransformPoint({float(p.x), float(p.y) - contentTop_});
    if (at.x < 0 || at.y < 0 || at.x > float(displayed_->width()) || at.y > float(displayed_->height()))
        return;
    clicks_.push_back({playTime_, at.x, at.y});
    playEnded_ = false;
    syncAnimation();
    scheduleJobs();
}

D2D1_COLOR_F App::background() const {
    // Transparente sobre Mica; sólido en pantalla completa o en Windows 10.
    return window_.hasBackdrop() && !window_.isFullscreen() && !dumpFullscreen_ ? D2D1::ColorF(0, 0.0f)
                                                                                    : D2D1::ColorF(light_ ? 0xF3F3F3 : 0x202020);
}

void App::applyTheme() {
    light_ = forcedLight_.value_or(LightMode());
    window_.setDark(!light_);
    overlay_.setTheme(light_, AccentColor(light_));
    if (!scheduler_)
        return;
    scheduler_->setDark(!light_);
    // Los SVG con otros colores para este modo se vuelven a dibujar; mientras, se ve el que había.
    cache_->removeIf([](const GpuImage& image) { return image.info().themed; });
    if (displayed_ && displayed_->info().themed) {
        displayedPath_.clear();
        playback_.reset();
        showCurrent();
    }
}

void App::viewChanged(bool now) {
    // Al ampliar por encima de la versión reducida hace falta la completa.
    if (displayedIsPreview_ && displayedPath_ == currentPath_ && !previewSuffices(*displayed_))
        scheduleJobs();
    if (now)
        render();  // cambio de tamaño de la ventana: el contenido debe seguir al marco sin retraso
    else
        invalidate();
    updateTitle();
}

// details: «JPEG · 3840×2400»; view: «40 %». Sin argumentos, todo junto (título de la ventana).
std::wstring App::describe(bool details, bool view) const {
    if (currentPath_.empty())
        return {};
    std::wstring text;
    const auto add = [&](const std::wstring& part) { text += text.empty() ? part : L" · " + part; };
    const bool ready = displayed_ && displayedPath_ == currentPath_;
    if (details) {
        if (ready) {
            const auto& info = displayed_->info();
            // Dimensiones tal como se ven, con la orientación EXIF aplicada.
            const bool swap = info.orientation >= 5;
            add(std::format(L"{} · {}×{}", info.format, swap ? info.height : info.width, swap ? info.width : info.height));
            if (info.hdr)
                add(L"HDR→SDR");
            if (displayed_->frameCount() > 1)
                add(i18n::Format(info.truncatedAnimation ? i18n::S::FramesCut : i18n::S::Frames, displayed_->frameCount()));
        } else if (const auto error = errors_.find(currentPath_); error != errors_.end()) {
            add(error->second);
        }
    }
    if (view) {
        if (ready) {
            std::wstring zoom = std::format(L"{:.0f} %", view_.zoom() * 100.0f);
            if (errors_.contains(currentPath_) && displayedIsPreview_)
                zoom += std::wstring(L" (") + i18n::Text(i18n::S::ReducedView) + L")";
            else if (!displaySettled())
                zoom += std::wstring(L" (") + i18n::Text(i18n::S::Loading) + L")";
            add(zoom);
        } else if (!errors_.contains(currentPath_)) {
            add(i18n::Text(i18n::S::Loading));
        }
    }
    return text;
}

void App::updateTitle() {
    std::wstring title =
        currentPath_.empty() ? L"Visor" : std::format(L"{} — {} — Visor", FileName(currentPath_), describe());
    if (title == windowTitle_)
        return;  // sin cambios (lo habitual al panear o mover el ratón): la ventana no recibe otro WM_SETTEXT
    windowTitle_ = std::move(title);
    SetWindowTextW(window_.hwnd(), windowTitle_.c_str());
}

// --bench: tiempo hasta la vista previa y hasta la imagen completa, y después
// el paso a la siguiente imagen ya precargada. Escribe una línea y sale.
// --bench: RAM del proceso (privada en uso, como el Administrador de tareas) y memoria de vídeo.
std::string App::memoryReport() const {
    PROCESS_MEMORY_COUNTERS_EX2 counters{};
    counters.cb = sizeof(counters);
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters));
    std::string report = std::format("memory: private_ws_mb={} commit_mb={} peak_ws_mb={}", counters.PrivateWorkingSetSize >> 20,
                                     counters.PrivateUsage >> 20, counters.PeakWorkingSetSize >> 20);
    wil::com_ptr<IDXGIAdapter> adapter;
    if (SUCCEEDED(gpu_->dxgi()->GetAdapter(adapter.put()))) {
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(adapter->GetDesc(&desc)))
            report += " gpu=\"" + Utf8(desc.Description) + "\"";
        if (const auto adapter3 = adapter.try_query<IDXGIAdapter3>()) {
            for (const auto group : {DXGI_MEMORY_SEGMENT_GROUP_LOCAL, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL}) {
                DXGI_QUERY_VIDEO_MEMORY_INFO info{};
                if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, group, &info)))
                    report += std::format(" {}_mb={}/{}", group == DXGI_MEMORY_SEGMENT_GROUP_LOCAL ? "vram" : "shared",
                                          info.CurrentUsage >> 20, info.Budget >> 20);
            }
        }
    }
    return report;
}

void App::benchStep() {
    // Fases: 0 carga de la actual, 1 espera al prefetch, 3 espera de asentamiento, 4 navegar, 2 fin.
    // Fases extra de --progressive: 5 subiendo tiles por el bucle principal, 6 completado.
    if (!bench_ || benchPhase_ == 2 || benchPhase_ == 3 || benchPhase_ == 5 || benchPhase_ == 8)
        return;
    if (resident_) {
        // Residente: de la creación del proceso que abre la imagen, y de recibirla, a la imagen en pantalla.
        if (background_ || (!displaySettled() && !errors_.contains(currentPath_)))
            return;
        WriteOutput(std::format("resident ok={} launch_to_full_ms={:.2f} open_to_full_ms={:.2f} (wait={:.2f} draw={:.2f} "
                                "present={:.2f}) {}\n",
                                displaySettled() ? 1 : 0, MsSince(request_.launched), MsSince(openStart_),
                                renderer_->lastWaitMs, renderer_->lastDrawMs, renderer_->lastPresentMs, benchDetail_));
        benchDetail_.clear();
        PostMessageW(window_.hwnd(), WM_CLOSE, 0, 0);
        return;
    }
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
        WriteOutput("  " + memoryReport() + "\n");
        WriteOutput(std::format("  display: hdr={} os_managed={} sdr_white={:.0f} peak={:.0f} icc_bytes={} lut={}\n",
                                display_.hdr ? 1 : 0, display_.osManaged ? 1 : 0, display_.sdrWhiteNits, display_.maxNits,
                                display_.icc.size(), renderer_->colorManaged() ? 1 : 0));
        if (benchSettle_)
            SetTimer(window_.hwnd(), kSettleTimer, 1500, nullptr);
        else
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
            if (displaySharp()) {
                benchFullMs_ = MsSince(openStart_);
                benchProcessMs_ = MsSinceProcessStart();
                benchPhase_ = 1;
                const auto& info = displayed_->info();
                benchDetail_ += std::format("format={} frames={} orientation={} size={}x{}; ",
                                            Utf8(info.format), displayed_->frameCount(),
                                            info.orientation, info.width, info.height);
                if (!dumpPath_.empty())
                    benchPhase_ = 7;  // volcado
            }
        }
        if (benchPhase_ == 0 && errors_.contains(currentPath_)) {
            // La completa falló (p. ej. demasiado grande): se espera a la vista reducida, si se pidió.
            if (!cache_->preview(currentPath_) && !noPreview_.contains(currentPath_))
                return;
            const std::wstring& error = errors_[currentPath_];
            benchDetail_ += "error=" + Utf8(error);
            if (displayed_ && displayedPath_ == currentPath_ && !dumpPath_.empty())
                benchDetail_ += renderer_->renderToFile(makeScene(Now()), dumpPath_) ? "; dump=preview" : "; dump=error " + renderer_->lastDumpError;
            return finish(-1);
        }
    }
    if (benchPhase_ == 7) {
        benchPhase_ = 1;
        if (dumpZoom_ > 0)
            view_.setZoomImmediately(dumpZoom_);
        if (!displaySharp()) {  // con ese zoom la versión reducida ya no basta: se espera a la completa o al detalle
            benchPhase_ = 0;
            scheduleJobs();
            return;
        }
        if (!playShown_.empty()) {
            // Ya en marcha (la segunda mitad): el peor hueco entre dos fotogramas y el mayor retraso de uno.
            const size_t count = playShown_.size() / 2 - 1;
            double gap = 0, late = 0;
            for (size_t i = count / 2 + 1; i <= count; ++i) {
                gap = std::max(gap, playShown_[i * 2] - playShown_[i * 2 - 2]);
                late = std::max(late, playShown_[i * 2] - playShown_[0] - playShown_[i * 2 + 1]);
            }
            if (count > 0)
                benchDetail_ += std::format("play: frames={} fps={:.1f} max_gap={:.1f} max_late={:.1f} time={:.4f}; ", count,
                                            count / (playShown_[count * 2] - playShown_[0]), gap * 1000, late * 1000, playTime_);
        }
        if (dumpProgressive_) {
            // El bucle principal sigue dibujando mientras queden tiles; render() avisa al acabar.
            benchPhase_ = 5;
            progressiveStart_ = Clock::now();
            invalidate();
            return;
        }
        if (uiFrames_ > 0) {
            // Coste de dibujar un fotograma con la interfaz (BeginDraw…EndDraw), por el camino normal.
            double total = 0, worst = 0;
            for (int i = 0; i < uiFrames_; ++i) {
                const double now = Now();
                prepareOverlay(now);
                updateLayout();
                renderer_->render(makeScene(now));
                total += renderer_->lastDrawMs;
                worst = std::max(worst, renderer_->lastDrawMs);
            }
            benchDetail_ += std::format("ui_frames={} draw_avg={:.3f} draw_max={:.3f}; ", uiFrames_, total / uiFrames_, worst);
        }
        if (std::exchange(themeSwitch_, false)) {
            forcedLight_ = !light_;
            benchPhase_ = 0;
            SendMessageW(window_.hwnd(), WM_SETTINGCHANGE, 0, LPARAM(L"ImmersiveColorSet"));
            if (!displaySharp())
                return;  // un SVG con otros colores para ese tema: se vuelve a decodificar
            benchPhase_ = 1;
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
        if (!folder_.listed())
            return;  // onFolderListed vuelve a llamar
        const size_t next = folder_.index() + 1;
        if (next >= folder_.size() || errors_.contains(folder_.at(next)) || tooBigToPrefetch_.contains(folder_.at(next)))
            return finish(-1);
        // Se espera a que termine todo el prefetch y a que la GPU se asiente,
        // que es la situación normal cuando el usuario pasa a la siguiente imagen.
        for (const std::wstring& path : prefetch_) {
            if (!cache_->full(path) && !errors_.contains(path) && !tooBigToPrefetch_.contains(path))
                return;
        }
        benchPhase_ = 3;
        SetTimer(window_.hwnd(), kBenchTimer, 300, nullptr);
    }
    if (benchPhase_ == 9 && displaySettled())
        return finish(MsSince(burstStart_));
    if (benchPhase_ == 4 && burstLeft_ != 0) {
        benchPhase_ = 8;
        navigationHeld_ = burstMs_ <= 33;  // a ese ritmo, la ráfaga equivale a mantener pulsada la tecla
        SetTimer(window_.hwnd(), kBurstTimer, burstMs_, nullptr);
        return;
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
        invalidate();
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
        if (wp != SIZE_MINIMIZED && !windowAnim_.active)
            applyClientSize();
        return 0;

    case WM_ENTERSIZEMOVE:
        finishWindowAnimation();  // el usuario toma el control de la ventana
        modal_ = true;
        break;

    case WM_ENTERMENULOOP:
        modal_ = true;
        break;

    case WM_EXITSIZEMOVE:
    case WM_EXITMENULOOP:
        modal_ = false;
        break;

    case WM_SETTINGCHANGE:
    case WM_DWMCOLORIZATIONCOLORCHANGED:
        applyTheme();  // el usuario cambió el modo o el color de énfasis de Windows
        invalidate();
        break;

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
        window_.updateIcons(HIWORD(wp));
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
        if (overlay_.onWheel({float(p.x), float(p.y)}, notches)) {
            invalidate();
            return 0;
        }
        view_.zoomAt(std::pow(1.25f, notches), {float(p.x), float(p.y) - contentTop_});
        viewChanged();
        return 0;
    }

    case WM_LBUTTONDOWN: {
        // Un clic en la interfaz (botón o miniatura) no empieza un arrastre.
        const Overlay::Hit hit = overlay_.hitTest({float(GET_X_LPARAM(lp)), float(GET_Y_LPARAM(lp))});
        if (hit.action == UiAction::ZoomSlider) {
            SetCapture(hwnd);
            sliderDragging_ = true;
            overlay_.onPress(hit.action);
            dragZoomSlider(float(GET_X_LPARAM(lp)));
            return 0;
        }
        if (hit.action != UiAction::None) {
            // La acción se ejecuta al bajar el botón (respuesta inmediata); se ve pulsado hasta soltarlo.
            SetCapture(hwnd);
            overlay_.onPress(hit.action);
            performAction(hit);
            return 0;
        }
        SetCapture(hwnd);
        dragging_ = true;
        pressed_ = POINT{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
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
        if (sliderDragging_) {
            dragZoomSlider(float(p.x));
        } else if (dragging_) {
            if (pressed_ && (std::abs(p.x - pressed_->x) > GetSystemMetrics(SM_CXDRAG) || std::abs(p.y - pressed_->y) > GetSystemMetrics(SM_CYDRAG)))
                pressed_.reset();
            view_.pan(float(p.x - lastMouse_.x), float(p.y - lastMouse_.y));
            lastMouse_ = p;
            invalidate();
        } else if (changed) {
            invalidate();
        }
        return 0;
    }

    case WM_MOUSELEAVE:
        trackingMouse_ = false;
        if (overlay_.onMouseLeave())
            invalidate();
        return 0;

    case WM_SETCURSOR:
        // En pantalla completa, con la interfaz oculta, también se oculta el cursor.
        if (LOWORD(lp) == HTCLIENT && window_.isFullscreen() && !overlay_.chromeVisible()) {
            SetCursor(nullptr);
            return TRUE;
        }
        break;

    case WM_LBUTTONUP:
        if (const auto point = std::exchange(pressed_, std::nullopt))
            clickImage(*point);
        ReleaseCapture();
        return 0;

    case WM_CAPTURECHANGED:
        dragging_ = sliderDragging_ = false;
        pressed_.reset();
        overlay_.onRelease();
        invalidate();
        return 0;

    case WM_LBUTTONDBLCLK: {
        // El segundo clic de un doble clic sobre un botón cuenta como otra pulsación.
        const Overlay::Hit hit = overlay_.hitTest({float(GET_X_LPARAM(lp)), float(GET_Y_LPARAM(lp))});
        if (hit.action == UiAction::ZoomSlider) {
            SetCapture(hwnd);
            sliderDragging_ = true;
            overlay_.onPress(hit.action);
            dragZoomSlider(float(GET_X_LPARAM(lp)));
            return 0;
        }
        if (hit.action != UiAction::None) {
            // La acción se ejecuta al bajar el botón (respuesta inmediata); se ve pulsado hasta soltarlo.
            SetCapture(hwnd);
            overlay_.onPress(hit.action);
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

    case WM_KEYUP:
    case WM_KILLFOCUS:  // la tecla se soltará en otra ventana
        if (std::exchange(navigationHeld_, false) && displayed_ && displayed_->info().vector)
            invalidate();  // la imagen en la que se ha parado se dibuja a su escala exacta
        break;

    case WM_KEYDOWN: {
        const bool ctrl = GetKeyState(VK_CONTROL) < 0;
        switch (wp) {
        case VK_RIGHT: case VK_NEXT: case VK_SPACE: case VK_LEFT: case VK_PRIOR: case VK_BACK:
            navigationHeld_ = true;
        }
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
            navigateToEnd(false);
            break;
        case VK_END:
            navigateToEnd(true);
            break;
        case 'O':
            if (ctrl)
                openDialog();
            break;
        case 'R':
            view_.rotate(1);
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
            invalidate();
            break;
        case VK_ESCAPE:
            if (overlay_.helpVisible()) {
                overlay_.toggleHelp();
                invalidate();
            } else if (window_.isFullscreen()) {
                window_.toggleFullscreen();
                invalidate();
            }
            break;
        case 'I':
            toggleInfo();
            break;
        case 'H':
        case VK_F1:
            overlay_.toggleHelp();
            invalidate();
            break;
        case VK_DELETE:
            deleteCurrent();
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
        if (wp == kBenchTimer) {
            KillTimer(hwnd, kBenchTimer);
            benchPhase_ = 4;
            benchStep();
        } else if (wp == kBurstTimer) {
            navigate(burstLeft_ > 0 ? +1 : -1);
            burstMisses_ += !displaySettled();  // el paso no encontró la imagen lista
            burstLeft_ += burstLeft_ > 0 ? -1 : 1;
            if (burstLeft_ == 0 && burstReturn_ > 0) {
                benchDetail_ += std::format("burst_misses={}; ", burstMisses_);
                burstMisses_ = 0;
                burstLeft_ = direction_ > 0 ? -burstReturn_ : burstReturn_;
                burstReturn_ = -1;  // la vuelta ya está en marcha
            } else if (burstLeft_ == 0) {
                KillTimer(hwnd, kBurstTimer);
                navigationHeld_ = false;
                benchDetail_ += std::format("{}={}; ", burstReturn_ < 0 ? "return_misses" : "burst_misses", burstMisses_);
                burstStart_ = Clock::now();
                benchPhase_ = 9;
                benchStep();
            }
        } else if (wp == kSettleTimer) {
            KillTimer(hwnd, kSettleTimer);
            WriteOutput(std::format("  settled: cache_mb={} ", cache_->used() >> 20) + memoryReport() + "\n");
            PostQuitMessage(exitCode_);
        } else if (wp == kIdleCacheTimer) {
            // 15 s en la misma imagen: fuera todo lo demás (también de la memoria del driver) y sin precargar hasta
            // que el usuario cambie de imagen. Un visor que se queda abierto no retiene memoria de vídeo.
            KillTimer(hwnd, kIdleCacheTimer);
            cacheIdle_ = true;
            cache_->keepOnly({currentPath_});
            dropFade();
            scheduleJobs();
            scheduleRelease();
            if (bench_)
                benchDetail_ += std::format("idle_cache: cache_mb={}; ", cache_->used() >> 20);
        } else if (wp == kChromeTimer) {
            KillTimer(hwnd, kChromeTimer);
            invalidate();  // la interfaz empieza a ocultarse o el aviso a desvanecerse
        }
        return 0;

    case WM_APP_FOLDER_CHANGED:
        onFolderChanged();
        return 0;

    case WM_APP_UPDATE:
        onUpdateChanged();
        return 0;

    case WM_APP_NEXT_FRAME:
        onAnimationTick();
        return 0;

    case WM_COPYDATA:
        // Otro Visor pasa una imagen. Se acepta solo estando oculto, y se responde ya: el trabajo va después, para
        // que ese proceso termine cuanto antes.
        if (background_) {
            if (auto request = ParseResidentRequest(reinterpret_cast<const COPYDATASTRUCT*>(lp))) {
                request_ = std::move(*request);
                background_ = false;
                PostMessageW(hwnd, WM_APP_LEAVE_BACKGROUND, 0, 0);
                return TRUE;
            }
        }
        return FALSE;

    case WM_APP_LEAVE_BACKGROUND:
        leaveBackground();
        return 0;

    case kResidentExitMessage:
        resident_ = false;
        MarkResident(hwnd, false);
        if (background_)
            DestroyWindow(hwnd);
        return 0;

    case WM_CLOSE:
        if (resident_) {
            enterBackground();
            return 0;
        }
        break;

    case WM_DESTROY:
        scheduler_.reset();
        PostQuitMessage(exitCode_);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
