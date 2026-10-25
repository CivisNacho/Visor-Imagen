#pragma once

#include <d2d1_1.h>
#include <dwrite.h>
#include <wil/com.h>

#include "i18n/Strings.h"

#include <string>
#include <utility>
#include <vector>

enum class UiAction { None, Previous, Next, RotateRight, FitToggle, Info, Fullscreen, ZoomSlider };

// Panel de información: cabecera con el nombre, tarjeta del archivo y tarjeta de la cámara (si hay EXIF).
struct InfoRow {
    const wchar_t* glyph;  // icono de Segoe Fluent Icons
    std::wstring key, value;
};
struct InfoModel {
    std::wstring position;               // «3 de 15» (el nombre ya está en la barra de título)
    std::vector<InfoRow> file;           // formato, dimensiones, tamaño, modificado
    std::wstring camera, lens;           // cabecera de la tarjeta de la cámara
    std::vector<std::wstring> exposure;  // fichas: «1/250 s», «f/2.8», «ISO 400», «33 mm»
    std::vector<InfoRow> shot;           // fecha de captura
    bool exifRead = false;               // sin datos de cámara tras leerla: se dice en vez de dejar el hueco
};

// Lo que la interfaz muestra, recalculado por App en cada fotograma.
struct OverlayModel {
    bool hasImage = false;
    std::wstring title;
    std::wstring details, zoom;  // error de la imagen abajo a la izquierda; «40 %» abajo a la derecha
    bool loading = false;
    bool fullscreen = false;
    float zoomT = 0, zoom100T = -1;  // control de zoom: posición actual y marca del 100 % (0…1; <0 = sin marca)
    bool canNavigate[2] = {false, false};  // [0] hay imagen anterior, [1] hay siguiente: botones laterales
    InfoModel info;  // panel de información
};

// Capa de interfaz dibujada con Direct2D/DirectWrite sobre la imagen: barra superior con botones,
// controles de zoom, panel de información, atajos, avisos y barra de carga. Se oculta sola tras
// unos segundos sin mover el ratón, con fundido, y no pide fotogramas mientras está en reposo.
class Overlay {
public:
    struct Hit {
        UiAction action = UiAction::None;
    };

    void setDpi(UINT dpi);
    void setViewport(float width, float height);
    // Ventana normal: los controles van en la barra de título (alto `height`, hasta `buttonsLeft`, donde
    // empiezan minimizar/maximizar/cerrar). height = 0: pantalla completa, barra flotante que se oculta.
    void setTitleBar(float height, float buttonsLeft, float inset);
    void setActive(bool active) { active_ = active; }
    // Donde empieza la zona de la imagen (bajo la barra de título).
    // Ancho de la zona de la imagen: el panel de información, al abrirse, le quita su espacio.
    float contentWidth() const;
    float contentBottom() const { return titleBar_ ? px(60) : 0; }  // barra inferior (= kBar)
    float contentTop() const { return titleBar_ ? titleHeight_ : 0; }
    // true si cambió algo visible (aparición, elemento resaltado).
    bool onMouseMove(D2D1_POINT_2F point, double now);
    bool onMouseLeave();
    Hit hitTest(D2D1_POINT_2F point) const;
    // Posición 0…1 del control de zoom bajo la coordenada x (para arrastrarlo).
    float zoomFraction(float x) const;

    void toggleInfo() { infoVisible_ = !infoVisible_; }
    float panelWidth() const;  // ancho del panel de información abierto (px)
    void toggleHelp() { helpVisible_ = !helpVisible_; }
    bool infoVisible() const { return infoVisible_; }
    bool helpVisible() const { return helpVisible_; }
    void setPinned(bool pinned) { pinned_ = pinned; }
    void showToast(std::wstring text, double now);

    // Avanza fundidos; true mientras haya que seguir dibujando fotogramas.
    bool update(const OverlayModel& model, double now);
    // Segundos hasta el próximo cambio sin intervención (ocultarse, retirar un aviso); < 0 si ninguno.
    double nextWake(double now) const;
    bool chromeVisible() const { return chromeAlpha_ > 0.01f; }

    void draw(ID2D1DeviceContext* dc, IDWriteFactory* dwrite, const OverlayModel& model, double now) const;
    void releaseDeviceResources() { brush_.reset(); }

private:
    struct Button {
        UiAction action;
        const wchar_t* glyph;
        i18n::S label;
    };
    float px(float dips) const { return dips * scale_; }
    D2D1_RECT_F barRect() const;
    D2D1_RECT_F panelRect() const;
    D2D1_RECT_F navRect(int side) const;
    D2D1_RECT_F fullscreenRect() const;
    D2D1_RECT_F zoomSliderRect() const;  // vacío si no cabe o no hay imagen
    D2D1_RECT_F footerRect() const;
    float barHeight() const;
    int navZone(D2D1_POINT_2F point) const;
    float infoOpen() const;
    D2D1_RECT_F buttonRect(size_t i) const;
    bool overChrome(D2D1_POINT_2F point) const;
    void ensureResources(ID2D1DeviceContext* dc, IDWriteFactory* dwrite) const;
    void fill(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float radius, UINT32 rgb, float alpha) const;
    void text(ID2D1DeviceContext* dc, const std::wstring& value, IDWriteTextFormat* format, const D2D1_RECT_F& rect,
              UINT32 rgb, float alpha) const;
    void drawInfo(ID2D1DeviceContext* dc, IDWriteFactory* dwrite, const InfoModel& info) const;

    static const std::vector<Button>& Buttons();

    float scale_ = 1, width_ = 0, height_ = 0;
    bool titleBar_ = false, active_ = true;
    float titleHeight_ = 0, captionLeft_ = 0, titleInset_ = 0;
    bool infoVisible_ = false, helpVisible_ = false, pinned_ = false;
    double lastMove_ = -100;
    bool mouseInside_ = false;
    D2D1_POINT_2F mouse_{-1, -1};
    bool hasImage_ = false;
    float chromeAlpha_ = 0;
    float navAlpha_[2] = {0, 0};
    bool navEnabled_[2] = {false, false};  // botón lateral con destino (no se pulsa si no lo tiene)
    float infoSlide_ = 0;  // 0 cerrado … 1 abierto, animado
    double lastUpdate_ = 0;
    double loadingSince_ = -1;
    std::wstring toast_;
    double toastUntil_ = -1;

    // Recursos de dibujo, creados al primer uso (dependientes del dispositivo los pinceles).
    mutable wil::com_ptr<ID2D1SolidColorBrush> brush_;
    mutable wil::com_ptr<IDWriteTextFormat> titleFormat_, subtitleFormat_, iconFormat_, smallFormat_, valueFormat_, rowIconFormat_;
    mutable UINT formatsDpi_ = 0;
};
