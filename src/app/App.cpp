#include "app/App.h"

#include "pipeline/MappedFile.h"

#include <shellapi.h>
#include <shobjidl.h>
#include <wil/resource.h>
#include <wil/result.h>
#include <windowsx.h>

#include <cmath>
#include <format>

namespace {

constexpr UINT WM_APP_LOADED = WM_APP + 1;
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

// Se ejecuta en el hilo de carga: archivo → decodificador → textura staging mapeada.
std::unique_ptr<LoadResult> Load(const std::stop_token& stop, const GpuDevice& gpu, const std::wstring& path) {
    auto result = std::make_unique<LoadResult>();
    const auto start = Clock::now();
    try {
        MappedFile file;
        auto decoder = file.open(path) ? CreateDecoder(file.bytes()) : nullptr;
        if (!file.bytes().data())
            result->error = L"No se pudo abrir el archivo.";
        else if (!decoder)
            result->error = L"Formato no soportado todavía.";
        else if (!SafeReadInfo(*decoder, result->info))
            result->error = L"El archivo está dañado o usa una variante no soportada.";
        else if (result->info.width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
                 result->info.height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION)
            result->error = L"Imagen mayor de 16384 px: requiere teselado (fase 6).";
        else {
            const auto mapStart = Clock::now();
            result->staging = gpu.createStaging(result->info.width, result->info.height);
            uint32_t pitch = 0;
            auto* data = static_cast<uint8_t*>(gpu.map(result->staging, pitch));
            result->mapMs = MsSince(mapStart);
            bool ok = false;
            if (data) {
                auto unmap = wil::scope_exit([&] { gpu.unmap(result->staging); });
                ok = SafeDecode(*decoder, {data, pitch}, stop);
            }
            if (!ok) {
                result->staging = {};
                result->error = L"No se pudo decodificar la imagen.";
            }
        }
    } catch (...) {
        result->staging = {};
        result->error = L"Error interno al cargar la imagen.";
    }
    result->decodeMs = MsSince(start);
    return result;
}

}  // namespace

int App::run(HINSTANCE instance, int showCommand, std::span<const std::wstring> args) {
    std::wstring file;
    for (const auto& arg : args) {
        if (arg == L"--bench")
            bench_ = true;
        else
            file = arg;
    }

    window_.create(instance, this);
    createGraphics();
    ShowWindow(window_.hwnd(), showCommand);

    if (!file.empty())
        open(file);
    else
        message_ = kHint;
    render();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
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
    view_.setViewport(float(rc.right), float(rc.bottom));
}

void App::onDeviceLost() {
    // Driver actualizado, GPU reiniciada o desconectada: se recrea todo sin cerrar la app.
    if (++deviceResets_ > 3)
        THROW_HR(DXGI_ERROR_DEVICE_REMOVED);
    cancelLoad();
    image_.reset();
    renderer_.reset();
    gpu_.reset();
    createGraphics();
    if (!path_.empty())
        open(path_);
    render();
}

void App::cancelLoad() {
    loader_.request_stop();
    if (loader_.joinable())
        loader_.join();
    std::lock_guard lock(pendingMutex_);
    pending_.reset();
}

void App::open(const std::wstring& path) {
    cancelLoad();
    path_ = path;
    const uint64_t generation = ++generation_;
    openStart_ = Clock::now();
    loader_ = std::jthread([this, generation, path, gpu = gpu_.get(), hwnd = window_.hwnd()](std::stop_token stop) {
        auto result = Load(stop, *gpu, path);
        if (stop.stop_requested())
            return;
        result->generation = generation;
        {
            std::lock_guard lock(pendingMutex_);
            pending_ = std::move(result);
        }
        PostMessageW(hwnd, WM_APP_LOADED, 0, 0);
    });
}

void App::openDialog() {
    auto dialog = wil::CoCreateInstance<IFileOpenDialog>(CLSID_FileOpenDialog);
    const COMDLG_FILTERSPEC filters[] = {
        {L"Imágenes", L"*.jpg;*.jpeg;*.jpe;*.jfif;*.png"},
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
        open(path.get());
}

void App::onLoaded() {
    std::unique_ptr<LoadResult> result;
    {
        std::lock_guard lock(pendingMutex_);
        result = std::move(pending_);
    }
    if (!result || result->generation != generation_)
        return;

    const double receivedMs = MsSince(openStart_);
    const auto uploadStart = Clock::now();
    if (result->error.empty()) {
        try {
            image_ = std::make_unique<GpuImage>(*gpu_, result->staging);
            info_ = result->info;
            view_.setImage(info_.width, info_.height);
            message_.clear();
        } catch (...) {
            image_.reset();
            message_ = L"No se pudo subir la imagen a la GPU.";
        }
    } else {
        image_.reset();
        message_ = result->error;
    }
    result->staging = {};  // la copia en VRAM ya está encolada; se libera la RAM
    const double uploadMs = MsSince(uploadStart);

    updateTitle();
    const auto renderStart = Clock::now();
    render();
    const double renderMs = MsSince(renderStart);

    if (bench_) {
        WriteOutput(std::format("ok={} size={}x{} map_ms={:.2f} decode_ms={:.2f} received_ms={:.2f} "
                                "upload_submit_ms={:.2f} render_ms={:.2f} (wait={:.2f} draw={:.2f} present={:.2f}) "
                                "open_to_frame_ms={:.2f} process_start_to_frame_ms={:.2f}\n",
                                image_ ? 1 : 0, info_.width, info_.height, result->mapMs, result->decodeMs,
                                receivedMs, uploadMs, renderMs, renderer_->lastWaitMs, renderer_->lastDrawMs,
                                renderer_->lastPresentMs, MsSince(openStart_), MsSinceProcessStart()));
        exitCode_ = image_ ? 0 : 1;
        // Segunda pasada para medir el estado estable (sin costes de calentamiento).
        if (image_ && ++benchRuns_ < 2)
            open(path_);
        else
            PostQuitMessage(exitCode_);
    }
}

void App::render() {
    // Sin nada que mostrar todavía (primera carga en curso) no se encola un frame vacío.
    if (!renderer_ || (!image_ && message_.empty()))
        return;
    Scene scene;
    scene.image = image_.get();
    scene.transform = view_.transform();
    scene.zoom = view_.zoom();
    scene.message = message_;
    scene.background = window_.hasBackdrop() && !window_.isFullscreen() ? D2D1::ColorF(0, 0.0f)
                                                                         : D2D1::ColorF(0x202020);
    bool ok = false;
    try {
        ok = renderer_->render(scene);
    } catch (...) {
    }
    if (!ok)
        onDeviceLost();
}

void App::viewChanged() {
    render();
    updateTitle();
}

void App::updateTitle() {
    std::wstring title = L"Visor";
    if (image_)
        title = std::format(L"{} — {} {}×{} — {:.0f} % — Visor", FileName(path_), info_.format, info_.width,
                            info_.height, view_.zoom() * 100.0f);
    else if (!path_.empty())
        title = std::format(L"{} — Visor", FileName(path_));
    SetWindowTextW(window_.hwnd(), title.c_str());
}

LRESULT App::handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_SIZE:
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

    case WM_KEYDOWN: {
        const bool ctrl = GetKeyState(VK_CONTROL) < 0;
        const bool shift = GetKeyState(VK_SHIFT) < 0;
        switch (wp) {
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
            open(path);
        DragFinish(drop);
        return 0;
    }

    case WM_APP_LOADED:
        onLoaded();
        return 0;

    case WM_DESTROY:
        cancelLoad();
        PostQuitMessage(exitCode_);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
