#pragma once

#include <d2d1_1.h>
#include <dwrite.h>
#include <wil/com.h>

#include <string>
#include <utility>
#include <vector>

class GpuImage;

enum class UiAction { None, Previous, Next, RotateLeft, RotateRight, FitToggle, Delete, Info, Help, Fullscreen, Thumbnail };

struct ThumbnailSlot {
    const GpuImage* image = nullptr;  // nullptr: aún sin miniatura
    size_t index = 0;                 // posición en la carpeta
    bool current = false;
};

// Lo que la interfaz muestra, recalculado por App en cada fotograma.
struct OverlayModel {
    bool hasImage = false;
    std::wstring title, subtitle;
    bool loading = false;
    bool fullscreen = false;
    std::vector<ThumbnailSlot> strip;
    std::vector<std::pair<std::wstring, std::wstring>> info;  // panel de información
};

// Capa de interfaz dibujada con Direct2D/DirectWrite sobre la imagen: barra superior con botones,
// tira de miniaturas, panel de información, atajos, avisos y barra de carga. Se oculta sola tras
// unos segundos sin mover el ratón, con fundido, y no pide fotogramas mientras está en reposo.
class Overlay {
public:
    struct Hit {
        UiAction action = UiAction::None;
        size_t index = 0;  // Thumbnail: posición en la carpeta
    };

    void setDpi(UINT dpi);
    void setViewport(float width, float height);
    // Ventana normal: los controles van en la barra de título (alto `height`, hasta `buttonsLeft`, donde
    // empiezan minimizar/maximizar/cerrar). height = 0: pantalla completa, barra flotante que se oculta.
    void setTitleBar(float height, float buttonsLeft);
    void setActive(bool active) { active_ = active; }
    // Donde empieza la zona de la imagen (bajo la barra de título).
    float contentTop() const { return titleBar_ ? titleHeight_ : 0; }
    // true si cambió algo visible (aparición, elemento resaltado).
    bool onMouseMove(D2D1_POINT_2F point, double now);
    bool onMouseLeave();
    Hit hitTest(D2D1_POINT_2F point) const;

    void toggleInfo() { infoVisible_ = !infoVisible_; }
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
    size_t stripCapacity() const;

    void draw(ID2D1DeviceContext* dc, IDWriteFactory* dwrite, const OverlayModel& model, double now) const;
    void releaseDeviceResources() { brush_.reset(); }

private:
    struct Button {
        UiAction action;
        const wchar_t* glyph;
        const wchar_t* label;
        bool mirrored;
    };
    float px(float dips) const { return dips * scale_; }
    D2D1_RECT_F barRect() const;
    D2D1_RECT_F stripRect() const;
    D2D1_RECT_F panelRect() const;
    D2D1_RECT_F buttonRect(size_t i) const;
    D2D1_RECT_F thumbRect(size_t slot, size_t currentSlot) const;
    bool overChrome(D2D1_POINT_2F point) const;
    void ensureResources(ID2D1DeviceContext* dc, IDWriteFactory* dwrite) const;
    void fill(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float radius, UINT32 rgb, float alpha) const;
    void text(ID2D1DeviceContext* dc, const std::wstring& value, IDWriteTextFormat* format, const D2D1_RECT_F& rect,
              UINT32 rgb, float alpha) const;

    static const std::vector<Button>& Buttons();

    float scale_ = 1, width_ = 0, height_ = 0;
    bool titleBar_ = false, active_ = true;
    float titleHeight_ = 0, captionLeft_ = 0;
    bool infoVisible_ = false, helpVisible_ = false, pinned_ = false;
    double lastMove_ = -100;
    bool mouseInside_ = false;
    D2D1_POINT_2F mouse_{-1, -1};
    float chromeAlpha_ = 0;
    double lastUpdate_ = 0;
    double loadingSince_ = -1;
    std::wstring toast_;
    double toastUntil_ = -1;
    size_t stripSlots_ = 0, stripCurrent_ = 0;  // del último modelo, para el hit-test de miniaturas
    std::vector<size_t> stripIndices_;

    // Recursos de dibujo, creados al primer uso (dependientes del dispositivo los pinceles).
    mutable wil::com_ptr<ID2D1SolidColorBrush> brush_;
    mutable wil::com_ptr<IDWriteTextFormat> titleFormat_, subtitleFormat_, iconFormat_, smallFormat_, valueFormat_;
    mutable UINT formatsDpi_ = 0;
};
