#include "app/Window.h"

#include "app/App.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <wil/result.h>
#include <windowsx.h>

#include <algorithm>

namespace {
// Definidos a mano para no depender de la versión del SDK.
constexpr DWORD kDwmUseImmersiveDarkMode = 20;
constexpr DWORD kDwmSystemBackdropType = 38;
constexpr int kBackdropMainWindow = 2;  // Mica

// Grosor del borde de redimensionado (el que queda fuera de pantalla al maximizar).
int FrameThickness(UINT dpi) {
    return GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
}
}  // namespace

void Window::create(HINSTANCE instance, App* app) {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    // Icono del recurso 1 (Visor.rc); updateIcons() pone después los del DPI real de la ventana.
    wc.hIcon = HICON(LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED));
    wc.hIconSm = HICON(LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                  GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    wc.lpszClassName = L"VisorWindow";
    RegisterClassExW(&wc);
    instance_ = instance;

    const UINT dpi = GetDpiForSystem();
    // Sin bitmap de redirección: todo el contenido llega por DirectComposition.
    hwnd_ = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, wc.lpszClassName, L"Visor", WS_OVERLAPPEDWINDOW,
                            CW_USEDEFAULT, CW_USEDEFAULT, MulDiv(kDefaultWidth, int(dpi), 96), MulDiv(kDefaultHeight, int(dpi), 96),
                            nullptr, nullptr, instance, app);
    THROW_LAST_ERROR_IF_NULL(hwnd_);
    updateIcons(GetDpiForWindow(hwnd_));
    DragAcceptFiles(hwnd_, TRUE);
    applyBackdrop();
    // Recalcula el área cliente con el marco propio (sin la barra de título estándar).
    SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

void Window::updateIcons(UINT dpi) {
    const auto load = [&](int metricX, int metricY) {
        return HICON(LoadImageW(instance_, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetricsForDpi(metricX, dpi),
                                GetSystemMetricsForDpi(metricY, dpi), LR_DEFAULTCOLOR));
    };
    wil::unique_hicon big(load(SM_CXICON, SM_CYICON)), smallIcon(load(SM_CXSMICON, SM_CYSMICON));  // «small» es macro de rpcndr.h
    if (!big || !smallIcon)
        return;
    SendMessageW(hwnd_, WM_SETICON, ICON_BIG, LPARAM(big.get()));
    SendMessageW(hwnd_, WM_SETICON, ICON_SMALL, LPARAM(smallIcon.get()));
    bigIcon_ = std::move(big);  // los anteriores se liberan ya sustituidos
    smallIcon_ = std::move(smallIcon);
}

void Window::setDark(bool dark) {
    dark_ = dark;
    const BOOL value = dark;
    if (hwnd_)
        DwmSetWindowAttribute(hwnd_, kDwmUseImmersiveDarkMode, &value, sizeof(value));
}

void Window::applyBackdrop() {
    setDark(dark_);
    const int backdrop = kBackdropMainWindow;
    // Falla en Windows 10: se usa un fondo sólido.
    backdrop_ = SUCCEEDED(DwmSetWindowAttribute(hwnd_, kDwmSystemBackdropType, &backdrop, sizeof(backdrop)));
    // El marco se extiende siempre: así DWM dibuja los botones de sistema sobre nuestra barra.
    const MARGINS margins{-1, -1, -1, -1};
    DwmExtendFrameIntoClientArea(hwnd_, &margins);
}

Window::Caption Window::caption() const {
    if (fullscreen_ || !hwnd_)
        return {};
    const UINT dpi = GetDpiForWindow(hwnd_);
    RECT client{};
    GetClientRect(hwnd_, &client);
    const float inset = IsZoomed(hwnd_) ? float(FrameThickness(dpi)) : 0.0f;
    Caption result{inset + float(MulDiv(40, int(dpi), 96)), float(client.right - MulDiv(3 * 46, int(dpi), 96)), inset};
    // Posición real de los botones de DWM, en coordenadas de ventana → de cliente.
    RECT bounds{};
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd_, DWMWA_CAPTION_BUTTON_BOUNDS, &bounds, sizeof(bounds))) &&
        bounds.bottom > bounds.top) {
        RECT window{};
        POINT origin{0, 0};
        GetWindowRect(hwnd_, &window);
        ClientToScreen(hwnd_, &origin);
        result.buttonsLeft = float(bounds.left - (origin.x - window.left));
        result.height = std::max(result.height, float(bounds.bottom - (origin.y - window.top)));
    }
    return result;
}

bool Window::frameMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT& result) const {
    if (fullscreen_)
        return false;
    // Botones de sistema (incluido el menú de diseños al pasar sobre maximizar).
    if (DwmDefWindowProc(hwnd, msg, wp, lp, &result))
        return true;
    const UINT dpi = GetDpiForWindow(hwnd);

    if (msg == WM_NCCALCSIZE && wp) {
        // Bordes laterales e inferior estándar; arriba nada: la barra de título la dibuja la app.
        auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lp);
        const LONG top = params->rgrc[0].top;
        DefWindowProcW(hwnd, msg, wp, lp);
        params->rgrc[0].top = top;
        // Maximizada el borde superior queda fuera de la pantalla (ver Caption::inset), pero el área cliente
        // no se desplaza: si no, DWM deja de reconocer (y de resaltar) sus botones de sistema.
        result = 0;
        return true;
    }

    if (msg == WM_NCHITTEST) {
        result = DefWindowProcW(hwnd, msg, wp, lp);  // bordes laterales e inferior
        if (result != HTCLIENT)
            return true;
        POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(hwnd, &p);
        RECT client{};
        GetClientRect(hwnd, &client);
        const int frame = FrameThickness(dpi);
        if (!IsZoomed(hwnd) && p.y < frame) {  // el borde superior ya no lo pone el marco estándar
            result = p.x < 2 * frame ? HTTOPLEFT : p.x >= client.right - 2 * frame ? HTTOPRIGHT : HTTOP;
            return true;
        }
        if (float(p.y) < caption().height)
            result = interactive_ && interactive_(p) ? HTCLIENT : HTCAPTION;
        return true;
    }
    return false;
}

void Window::toggleFullscreen() {
    const LONG_PTR style = GetWindowLongPtrW(hwnd_, GWL_STYLE);
    if (!fullscreen_) {
        MONITORINFO mi{sizeof(mi)};
        if (!GetWindowPlacement(hwnd_, &placement_) ||
            !GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi))
            return;
        fullscreen_ = true;
        SetWindowLongPtrW(hwnd_, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
        SetWindowPos(hwnd_, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    } else {
        fullscreen_ = false;
        SetWindowLongPtrW(hwnd_, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(hwnd_, &placement_);
        SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
}

LRESULT CALLBACK Window::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
    }
    if (auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA)))
        return app->handleMessage(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}
