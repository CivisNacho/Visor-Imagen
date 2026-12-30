#pragma once

#include <windows.h>

#include <wil/resource.h>

#include <functional>

class App;

// Ventana Win32 con fondo Mica, modo claro u oscuro y pantalla completa sin bordes. La barra de título es
// propia: la app dibuja en ella y Windows (DWM) sigue dibujando minimizar, maximizar y cerrar.
class Window {
public:
    struct Caption {
        float height = 0;       // alto de la barra de título, en píxeles de cliente (0 en pantalla completa)
        float buttonsLeft = 0;  // x donde empiezan los botones de sistema
        float inset = 0;        // maximizada: parte superior del cliente que queda fuera de la pantalla
    };

    static constexpr int kDefaultWidth = 960, kDefaultHeight = 600;  // en DIP, hasta conocer la imagen

    void create(HINSTANCE instance, App* app);
    HWND hwnd() const { return hwnd_; }

    void toggleFullscreen();
    bool isFullscreen() const { return fullscreen_; }
    bool hasBackdrop() const { return backdrop_; }
    // Mica y botones de sistema en oscuro o en claro. Antes o después de crear la ventana.
    void setDark(bool dark);
    // Iconos de la ventana (barra de tareas, Alt+Tab, barra de título) al tamaño de ese DPI.
    void updateIcons(UINT dpi);

    Caption caption() const;
    // Qué puntos de la barra de título son controles de la app (el resto sirve para arrastrar la ventana).
    void setInteractiveTest(std::function<bool(POINT)> test) { interactive_ = std::move(test); }
    // Mensajes del marco propio (cálculo del área cliente, hit-test, botones de DWM). true si lo atendió.
    bool frameMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT& result) const;

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void applyBackdrop();

    HWND hwnd_ = nullptr;
    HINSTANCE instance_ = nullptr;
    wil::unique_hicon bigIcon_, smallIcon_;
    bool fullscreen_ = false;
    bool backdrop_ = false;
    bool dark_ = true;
    WINDOWPLACEMENT placement_{sizeof(WINDOWPLACEMENT)};
    std::function<bool(POINT)> interactive_;
};
