#pragma once

#include <d2d1_1.h>
#include <dwrite.h>
#include <wil/com.h>

#include "i18n/Strings.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

enum class UiAction { None, Previous, Next, RotateRight, FitToggle, Info, Fullscreen, ZoomSlider, Open, Update, DismissUpdate, AutoUpdate, CheckUpdate, Count };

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

// Colores de la interfaz. Los rellenos, bordes y textos son `text` con distintas opacidades, salvo los que se indican.
// Por defecto, el tema oscuro; Overlay::setTheme pone el claro.
struct UiTheme {
    UINT32 accent = 0x60CDFF;    // color de énfasis de Windows, en la variante que contrasta con el fondo
    UINT32 onAccent = 0x000000; // texto sobre el color de énfasis
    UINT32 text = 0xFFFFFF;
    UINT32 surface = 0x2C2C2C;  // superficies elevadas (etiquetas, avisos, ayuda, botones laterales)
    UINT32 card = 0xFFFFFF;     // tarjetas del panel, translúcidas sobre el fondo de la ventana
    float cardFill = 0.05f, cardStroke = 0.075f;
    UINT32 thumb = 0x454545;    // círculo exterior del tirador del zoom
    float track = 0.30f;        // pista del control de zoom
    UINT32 scrim = 0x000000;    // degradado de las barras en pantalla completa
    float veil = 0.45f;         // velo negro bajo la ayuda
    float tint = 1.0f, shadow = 1.0f;  // intensidad de los resaltados y de las sombras
};

// Lo que la interfaz muestra, recalculado por App en cada fotograma.
struct OverlayModel {
    bool hasImage = false;  // false: estado vacío (icono, indicación y botón de abrir)
    std::wstring title;
    std::wstring details, zoom;  // error de la imagen abajo a la izquierda; «40 %» abajo a la derecha
    bool loading = false;
    bool fullscreen = false;
    float zoomT = 0, zoom100T = -1;  // control de zoom: posición actual y marca del 100 % (0…1; <0 = sin marca)
    bool canNavigate[2] = {false, false};  // [0] hay imagen anterior, [1] hay siguiente: botones laterales
    std::wstring notice;              // barra de actualización, sobre la imagen; vacío: sin ella
    std::wstring noticeButton;        // su botón; vacío: solo el aspa
    float noticeProgress = -1;        // barra de progreso (0…1); <0: sin ella
    bool noticeError = false;         // icono de error en vez de información
    const wchar_t* noticeDismiss = L"";  // etiqueta del aspa
    bool canUpdate = false, autoUpdate = false;  // pie de la ayuda: casilla de la consulta mensual y «Buscar ahora»
    const InfoModel* info = nullptr;  // panel de información (solo si está abierto)
};

// Capa de interfaz dibujada con Direct2D/DirectWrite sobre la imagen: barra superior con botones,
// controles de zoom, panel de información, atajos, avisos y barra de carga. Se oculta sola tras
// unos segundos sin mover el ratón, con fundido, y no pide fotogramas mientras está en reposo.
// Todos los estados (resaltado, pulsación, etiquetas, avisos) se animan; los textos se maquetan una vez
// y se reutilizan entre fotogramas.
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
    void setTheme(bool light, UINT32 accent);
    // Donde empieza la zona de la imagen (bajo la barra de título).
    // Ancho de la zona de la imagen: el panel de información, al abrirse, le quita su espacio.
    float contentWidth() const;
    float contentBottom() const { return titleBar_ ? px(60) : 0; }  // barra inferior (= kBar)
    float contentTop() const { return titleBar_ ? titleHeight_ : 0; }
    // true si cambió algo visible (aparición, elemento resaltado).
    bool onMouseMove(D2D1_POINT_2F point, double now);
    bool onMouseLeave();
    // Botón que se mantiene pulsado (hasta onRelease): se dibuja hundido.
    void onPress(UiAction action) { pressed_ = action; }
    void onRelease() { pressed_ = UiAction::None; }
    // Rueda del ratón: true si la interfaz la consume (sobre el panel de información).
    bool onWheel(D2D1_POINT_2F point, float notches);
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
    // Como recién creada (paneles cerrados, sin avisos ni resaltados), conservando textos y recursos ya preparados.
    void reset();

    // Avanza las animaciones; true mientras haya que seguir dibujando fotogramas.
    bool update(const OverlayModel& model, double now);
    // Segundos hasta el próximo cambio sin intervención (ocultarse, retirar un aviso, mostrar una etiqueta);
    // < 0 si ninguno.
    double nextWake(double now) const;
    bool chromeVisible() const { return chromeAlpha_ > 0.01f; }

    void draw(ID2D1DeviceContext* dc, IDWriteFactory* dwrite, const OverlayModel& model, double now) const;
    void releaseDeviceResources();

private:
    struct Button {
        UiAction action;
        const wchar_t* glyph;
        i18n::S label;
    };
    // Texto ya maquetado, reutilizado entre fotogramas (crear un IDWriteTextLayout es lo caro de dibujar texto).
    struct TextEntry {
        IDWriteTextFormat* format;
        float width, height;
        bool paragraph;
        std::wstring text;
        wil::com_ptr<IDWriteTextLayout> layout;
        DWRITE_TEXT_METRICS metrics;
        uint32_t used;
    };
    struct KeyPiece {
        std::wstring text;
        bool key;  // tecla (ficha) o separador («/»)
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
    float hover(UiAction action) const { return hover_[size_t(action)]; }
    float press(UiAction action) const { return press_[size_t(action)]; }

    void ensureResources(ID2D1DeviceContext* dc, IDWriteFactory* dwrite) const;
    void fill(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float radius, UINT32 rgb, float alpha) const;
    void stroke(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float radius, UINT32 rgb, float alpha) const;
    void shadow(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float radius, float alpha) const;
    // Superficie elevada (etiquetas, avisos, tarjetas flotantes): sombra, relleno y borde fino.
    void surface(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float radius, float alpha, float shadowAlpha = 0.28f) const;
    const TextEntry& entry(std::wstring_view value, IDWriteTextFormat* format, float width, float height,
                           bool paragraph = false) const;
    // Texto dentro de un rectángulo (alineado y recortado según su formato).
    void text(ID2D1DeviceContext* dc, std::wstring_view value, IDWriteTextFormat* format, const D2D1_RECT_F& rect,
              UINT32 rgb, float alpha) const;
    // Línea sin ajuste, centrada en vertical entre top y bottom; devuelve su ancho. lineWidth solo la mide.
    float line(ID2D1DeviceContext* dc, std::wstring_view value, IDWriteTextFormat* format, float x, float top, float bottom,
               UINT32 rgb, float alpha) const;
    float lineWidth(std::wstring_view value, IDWriteTextFormat* format, float height) const;
    // Icono centrado en el rectángulo, con escala (pulsación).
    void glyph(ID2D1DeviceContext* dc, const wchar_t* value, IDWriteTextFormat* format, const D2D1_RECT_F& rect, float alpha,
               float scale = 1.0f) const;
    void iconButton(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, UiAction action, const wchar_t* value, float alpha,
                    float textAlpha) const;
    void tooltip(ID2D1DeviceContext* dc, const wchar_t* label, const D2D1_RECT_F& anchor, bool above, float alpha) const;
    void drawInfo(ID2D1DeviceContext* dc, const InfoModel& info) const;
    void drawEmpty(ID2D1DeviceContext* dc) const;
    void drawHelp(ID2D1DeviceContext* dc, const OverlayModel& model) const;
    float textPrimary() const;
    void subtleFill(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, UiAction action, float alpha) const;
    void drawNotice(ID2D1DeviceContext* dc, const OverlayModel& model) const;

    static const std::vector<Button>& Buttons();

    float scale_ = 1, width_ = 0, height_ = 0;
    bool titleBar_ = false, active_ = true;
    float titleHeight_ = 0, captionLeft_ = 0, titleInset_ = 0;
    bool infoVisible_ = false, helpVisible_ = false, pinned_ = false;
    UiTheme theme_;
    double lastMove_ = -100;
    bool mouseInside_ = false;
    D2D1_POINT_2F mouse_{-1, -1};
    bool hasImage_ = false;
    bool moving_ = false;  // el último update dejó animaciones en curso
    float chromeAlpha_ = 0;
    float navAlpha_[2] = {0, 0};
    bool navEnabled_[2] = {false, false};  // botón lateral con destino (no se pulsa si no lo tiene)
    float infoSlide_ = 0;  // 0 cerrado … 1 abierto, animado
    float helpAlpha_ = 0;
    float infoScroll_ = 0, infoScrollTarget_ = 0;  // desplazamiento del panel (px), mostrado y de destino
    mutable float infoExtent_ = 0;                 // alto de su contenido (se mide al dibujar)
    // Resaltado y pulsación de cada control (0…1), animados.
    float hover_[size_t(UiAction::Count)] = {}, press_[size_t(UiAction::Count)] = {};
    UiAction pressed_ = UiAction::None;
    // Etiqueta del botón bajo el cursor: aparece tras una pausa y cambia al instante entre botones vecinos.
    UiAction tipHover_ = UiAction::None, tipAction_ = UiAction::None;
    double tipSince_ = 0;
    float tipAlpha_ = 0;
    double lastUpdate_ = 0;
    double loadingSince_ = -1;
    std::wstring toast_;
    double toastStart_ = -1, toastUntil_ = -1;
    float noticeAlpha_ = 0;
    mutable float noticeHeight_ = 0;  // se mide al dibujar
    // Controles de la barra de actualización y del pie de la ayuda (se colocan al dibujar; vacíos si no están).
    mutable D2D1_RECT_F updateRect_{}, dismissRect_{}, autoRect_{}, checkRect_{};
    mutable D2D1_RECT_F openRect_{};  // botón «Abrir» del estado vacío (se coloca al dibujar)

    // Recursos de dibujo, creados al primer uso (dependientes del dispositivo los pinceles).
    mutable wil::com_ptr<ID2D1SolidColorBrush> brush_;
    mutable wil::com_ptr<ID2D1LinearGradientBrush> scrim_;  // degradado de las barras en pantalla completa
    mutable wil::com_ptr<ID2D1StrokeStyle> dashes_;
    mutable wil::com_ptr<IDWriteFactory> dwrite_;
    mutable wil::com_ptr<IDWriteTextFormat> titleFormat_, headFormat_, iconFormat_, smallFormat_, captionFormat_, valueFormat_,
        cameraFormat_, rowIconFormat_, tickFormat_, controlFormat_, strongFormat_, bigIconFormat_, hintFormat_, bodyFormat_, buttonFormat_;
    mutable UINT formatsDpi_ = 0;
    mutable std::vector<TextEntry> texts_;
    mutable uint32_t frame_ = 0;
    mutable std::vector<std::vector<KeyPiece>> helpKeys_;  // teclas de cada fila de la ayuda, ya separadas
};
