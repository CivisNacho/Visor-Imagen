#pragma once

#include <windows.h>

class App;

// Ventana Win32 con fondo Mica, modo oscuro y pantalla completa sin bordes.
class Window {
public:
    void create(HINSTANCE instance, App* app);
    HWND hwnd() const { return hwnd_; }

    void toggleFullscreen();
    bool isFullscreen() const { return fullscreen_; }
    bool hasBackdrop() const { return backdrop_; }

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void applyBackdrop();

    HWND hwnd_ = nullptr;
    bool fullscreen_ = false;
    bool backdrop_ = false;
    WINDOWPLACEMENT placement_{sizeof(WINDOWPLACEMENT)};
};
