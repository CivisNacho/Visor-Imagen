#pragma once

#include <windows.h>

#include <functional>

class App;

// Ventana Win32 con fondo Mica, modo oscuro y pantalla completa sin bordes. La barra de título es
// propia: la app dibuja en ella y Windows (DWM) sigue dibujando minimizar, maximizar y cerrar.
class Window {
public:
    struct Caption {
        float height = 0;       // alto de la barra de título, en píxeles de cliente (0 en pantalla completa)
        float buttonsLeft = 0;  // x donde empiezan los botones de sistema
    };

    void create(HINSTANCE instance, App* app);
    HWND hwnd() const { return hwnd_; }

    void toggleFullscreen();
    bool isFullscreen() const { return fullscreen_; }
    bool hasBackdrop() const { return backdrop_; }

    Caption caption() const;
    // Qué puntos de la barra de título son controles de la app (el resto sirve para arrastrar la ventana).
    void setInteractiveTest(std::function<bool(POINT)> test) { interactive_ = std::move(test); }
    // Mensajes del marco propio (cálculo del área cliente, hit-test, botones de DWM). true si lo atendió.
    bool frameMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, LRESULT& result) const;

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void applyBackdrop();

    HWND hwnd_ = nullptr;
    bool fullscreen_ = false;
    bool backdrop_ = false;
    WINDOWPLACEMENT placement_{sizeof(WINDOWPLACEMENT)};
    std::function<bool(POINT)> interactive_;
};
