#include "ui/Overlay.h"

#include <wil/result.h>

#include <algorithm>
#include <cmath>

namespace {

// Medidas en DIP (se escalan con el DPI).
constexpr float kBar = 60, kBarTop = 40, kButton = 36, kTopButton = 32, kButtonGap = 2, kMargin = 12;  // barra inferior y superior (fallback); botones; margen
constexpr float kPanel = 320;
constexpr float kZoomText = 56, kSliderMin = 72, kSliderMax = 200, kSliderThumb = 20, kSliderShowAt = 480;  // control de zoom (DIP)
constexpr float kNavW = 36, kNavH = 64, kNavInset = 12, kNavReach = 120;  // botones laterales (estilo FlipView de Windows 11): tamaño, margen y zona que los revela
constexpr double kIdleHide = 2.0;   // segundos sin mover el ratón hasta ocultarse
constexpr float kFadeSpeed = 8.0f;  // ~125 ms
constexpr float kSlideSpeed = 5.0f; // ~200 ms
constexpr float kHoverIn = 16.0f, kHoverOut = 9.0f;   // resaltado: entra en ~60 ms, sale en ~110 ms
constexpr float kPressIn = 30.0f, kPressOut = 10.0f;  // pulsación: inmediata al bajar, suave al soltar
constexpr float kHelpSpeed = 9.0f;
constexpr double kLoadingDelay = 0.15;
constexpr double kTipDelay = 0.45;  // pausa sobre un botón hasta que aparece su etiqueta
constexpr double kToastIn = 0.2, kToastOut = 0.3, kToastTime = 2.5;
constexpr float kWide = 8192.0f;  // ancho de maquetación de las líneas sin ajuste
constexpr float kPi = 3.14159265f;

constexpr float kPanelGap = 4;  // del borde de la imagen a las tarjetas del panel (a la derecha, kMargin)

float Approach(float value, float target, float step) {
    return target > value ? std::min(target, value + step) : std::max(target, value - step);
}

float EaseOut(float t) {  // cúbica: rápida al empezar, suave al llegar
    const float u = 1 - std::clamp(t, 0.0f, 1.0f);
    return 1 - u * u * u;
}

const wchar_t* PickFont(IDWriteFactory* dwrite, std::initializer_list<const wchar_t*> candidates) {
    wil::com_ptr<IDWriteFontCollection> fonts;
    if (SUCCEEDED(dwrite->GetSystemFontCollection(fonts.put()))) {
        for (const wchar_t* name : candidates) {
            UINT32 index = 0;
            BOOL exists = FALSE;
            if (SUCCEEDED(fonts->FindFamilyName(name, &index, &exists)) && exists)
                return name;
        }
    }
    return L"Segoe UI";
}

}  // namespace

const std::vector<Overlay::Button>& Overlay::Buttons() {
    static const std::vector<Button> buttons = {
        {UiAction::RotateRight, L"", i18n::S::RotateRight},
        {UiAction::FitToggle, L"", i18n::S::FitToggle},
        {UiAction::Info, L"", i18n::S::Info},
    };
    return buttons;
}

void Overlay::setDpi(UINT dpi) {
    scale_ = float(dpi) / 96.0f;
}

void Overlay::setViewport(float width, float height) {
    width_ = width;
    height_ = height;
}

void Overlay::setTitleBar(float height, float buttonsLeft, float inset) {
    titleInset_ = inset;
    titleBar_ = height > 0;
    titleHeight_ = height;
    captionLeft_ = buttonsLeft;
}

// Barra superior: la de título (alto dado por la ventana) o, en pantalla completa, la flotante.
float Overlay::barHeight() const {
    return titleBar_ ? titleHeight_ : px(kBarTop);
}

D2D1_RECT_F Overlay::barRect() const {
    return D2D1::RectF(0, 0, width_, barHeight());
}

// Barra inferior: bajo la zona de la imagen (el panel lateral queda a su derecha).
D2D1_RECT_F Overlay::footerRect() const {
    return D2D1::RectF(0, height_ - px(kBar), contentWidth(), height_);
}

float Overlay::infoOpen() const {
    return infoSlide_ * infoSlide_ * (3 - 2 * infoSlide_);  // smoothstep
}

float Overlay::panelWidth() const {
    return px(kPanel);
}

float Overlay::contentWidth() const {
    return std::max(1.0f, width_ - px(kPanel) * infoOpen());
}

// Panel lateral integrado en la ventana: desliza desde el borde derecho y la imagen cede ese espacio.
D2D1_RECT_F Overlay::panelRect() const {
    const float top = contentTop();
    return D2D1::RectF(width_ - px(kPanel) * infoOpen(), top, width_ - px(kPanel) * infoOpen() + px(kPanel), height_);
}

// Control de zoom: a la izquierda del porcentaje. Se adapta al ancho (18 % de la zona de la imagen, entre
// 72 y 200 DIP) y desaparece en ventanas estrechas, donde los datos de la imagen necesitan el sitio.
D2D1_RECT_F Overlay::zoomSliderRect() const {
    if (!hasImage_ || contentWidth() < px(kSliderShowAt))
        return {};
    const D2D1_RECT_F fs = fullscreenRect();
    const float w = std::clamp(contentWidth() * 0.18f, px(kSliderMin), px(kSliderMax));
    const float right = fs.left - px(8 + kZoomText);
    const float cy = (fs.top + fs.bottom) / 2;
    return D2D1::RectF(right - w, cy - px(kSliderThumb) / 2, right, cy + px(kSliderThumb) / 2);
}

float Overlay::zoomFraction(float x) const {
    const D2D1_RECT_F r = zoomSliderRect();
    const float travel = (r.right - r.left) - px(kSliderThumb);
    return travel > 0 ? std::clamp((x - r.left - px(kSliderThumb) / 2) / travel, 0.0f, 1.0f) : 0.0f;
}

// Controles de la barra superior, con el mismo margen a los bordes que los de la inferior.
D2D1_RECT_F Overlay::buttonRect(size_t i) const {
    const float x = px(kMargin) + float(i) * (px(kTopButton) + px(kButtonGap));
    const float y = titleInset_ + (barHeight() - titleInset_ - px(kTopButton)) / 2;
    return D2D1::RectF(x, y, x + px(kTopButton), y + px(kTopButton));
}

// Pantalla completa: abajo a la derecha, dentro de la barra inferior.
D2D1_RECT_F Overlay::fullscreenRect() const {
    const float right = contentWidth() - px(kMargin);
    const float y = height_ - px(kBar) + (px(kBar) - px(kButton)) / 2;
    return D2D1::RectF(right - px(kButton), y, right, y + px(kButton));
}

// Botones laterales de anterior (0) y siguiente (1), centrados en vertical sobre la zona de la imagen.
D2D1_RECT_F Overlay::navRect(int side) const {
    const float top = contentTop(), bottom = height_ - contentBottom();
    const float y = (top + bottom) / 2 - px(kNavH) / 2;
    const float x = side == 0 ? px(kNavInset) : contentWidth() - px(kNavInset + kNavW);
    return D2D1::RectF(x, y, x + px(kNavW), y + px(kNavH));
}

// Zona de revelado de cada lateral: la franja de los bordes de la imagen.
int Overlay::navZone(D2D1_POINT_2F p) const {
    if (p.y < contentTop() || p.y >= height_ - contentBottom())
        return -1;
    if (p.x >= 0 && p.x < px(kNavReach))
        return 0;
    if (p.x < contentWidth() && p.x >= contentWidth() - px(kNavReach))
        return 1;
    return -1;
}

bool Overlay::overChrome(D2D1_POINT_2F p) const {
    const auto inside = [&](const D2D1_RECT_F& r) { return p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom; };
    return (!titleBar_ && (inside(barRect()) || inside(footerRect()))) || (infoSlide_ > 0 && inside(panelRect())) || inside(fullscreenRect());
}

bool Overlay::onMouseMove(D2D1_POINT_2F point, double now) {
    const bool wasHidden = chromeAlpha_ < 0.99f;
    const Hit before = hitTest(mouse_);
    const int zoneBefore = navZone(mouse_);
    mouse_ = point;
    mouseInside_ = true;
    lastMove_ = now;
    const Hit after = hitTest(point);
    return wasHidden || before.action != after.action || zoneBefore != navZone(point);
}

bool Overlay::onMouseLeave() {
    mouseInside_ = false;
    mouse_ = {-1, -1};
    lastMove_ = -100;
    return true;
}

Overlay::Hit Overlay::hitTest(D2D1_POINT_2F p) const {
    const auto inside = [&](const D2D1_RECT_F& r) { return p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom; };
    if (helpVisible_) {
        if (inside(autoRect_))
            return {UiAction::AutoUpdate};
        if (inside(checkRect_))
            return {UiAction::CheckUpdate};
    } else if (inside(updateRect_)) {
        return {UiAction::Update};
    } else if (inside(dismissRect_)) {
        return {UiAction::DismissUpdate};
    }
    // Las barras de la ventana están siempre; en pantalla completa, solo con la interfaz visible.
    if (titleBar_ || chromeAlpha_ >= 0.5f) {
        for (size_t i = 0; i < Buttons().size(); ++i) {
            if (inside(buttonRect(i)))
                return {Buttons()[i].action};
        }
        if (inside(fullscreenRect()))
            return {UiAction::Fullscreen};
        if (inside(zoomSliderRect()))
            return {UiAction::ZoomSlider};
    }
    if (!hasImage_ && inside(openRect_))
        return {UiAction::Open};
    for (int side = 0; side < 2; ++side) {
        if (navEnabled_[side] && navAlpha_[side] >= 0.3f && inside(navRect(side)))
            return {side == 0 ? UiAction::Previous : UiAction::Next};
    }
    return {};
}

void Overlay::showToast(std::wstring text, double now) {
    toast_ = std::move(text);
    toastStart_ = now;
    toastUntil_ = now + kToastTime;
}

void Overlay::setTheme(bool light, UINT32 accent) {
    theme_ = {};
    if (light) {
        // Sobre claro los mismos matices en negro pesan más: resaltados y sombras más suaves.
        theme_.onAccent = 0xFFFFFF;
        theme_.text = 0x000000;
        theme_.surface = 0xFCFCFC;
        theme_.cardFill = 0.70f;
        theme_.thumb = 0xFFFFFF;
        theme_.track = 0.45f;
        theme_.scrim = 0xFFFFFF;
        theme_.veil = 0.30f;
        theme_.tint = theme_.shadow = 0.55f;
    }
    theme_.accent = accent;
    scrim_.reset();  // lleva el color dentro
}

void Overlay::reset() {
    onMouseLeave();
    onRelease();
    infoVisible_ = helpVisible_ = moving_ = false;
    updateRect_ = dismissRect_ = autoRect_ = checkRect_ = {};
    noticeAlpha_ = chromeAlpha_ = infoSlide_ = helpAlpha_ = infoScroll_ = infoScrollTarget_ = tipAlpha_ = 0;
    navAlpha_[0] = navAlpha_[1] = 0;
    std::ranges::fill(hover_, 0.0f);
    std::ranges::fill(press_, 0.0f);
    tipHover_ = tipAction_ = UiAction::None;
    toast_.clear();
    toastStart_ = toastUntil_ = loadingSince_ = -1;
}

bool Overlay::update(const OverlayModel& model, double now) {
    hasImage_ = model.hasImage;
    float dt = float(std::clamp(now - lastUpdate_, 0.0, 0.1));
    if (!moving_)
        dt = std::min(dt, 1.0f / 60);  // primer fotograma tras el reposo: la animación empieza desde el principio
    lastUpdate_ = now;
    bool moving = false;
    const auto approach = [&](float& value, float target, float speed) {
        value = pinned_ ? target : Approach(value, target, speed * dt);
        moving |= value != target;
    };

    const bool hold = pinned_ || infoVisible_ || helpVisible_ || !model.hasImage || (mouseInside_ && overChrome(mouse_));
    approach(chromeAlpha_, hold || now - lastMove_ < kIdleHide ? 1.0f : 0.0f, kFadeSpeed);
    approach(infoSlide_, infoVisible_ && model.hasImage ? 1.0f : 0.0f, kSlideSpeed);
    approach(helpAlpha_, helpVisible_ ? 1.0f : 0.0f, kHelpSpeed);
    // En pantalla completa no se interrumpe: la barra de actualización espera a la ventana normal.
    if (model.notice.empty() || !titleBar_)
        noticeAlpha_ = 0;
    else
        approach(noticeAlpha_, helpVisible_ ? 0.0f : 1.0f, kSlideSpeed);  // tampoco se trasluce tras la ayuda

    // Desplazamiento del panel: dentro de lo que sobra de su contenido, con suavizado.
    infoScrollTarget_ = std::clamp(infoScrollTarget_, 0.0f, std::max(0.0f, infoExtent_ - (height_ - contentTop())));
    infoScroll_ += (infoScrollTarget_ - infoScroll_) * (pinned_ ? 1.0f : 1.0f - std::exp(-dt * 20.0f));
    if (std::fabs(infoScrollTarget_ - infoScroll_) < 0.5f)
        infoScroll_ = infoScrollTarget_;
    moving |= infoScroll_ != infoScrollTarget_;

    if (model.loading && loadingSince_ < 0)
        loadingSince_ = now;
    else if (!model.loading)
        loadingSince_ = -1;
    moving |= loadingSince_ >= 0;

    // Botones laterales: aparecen al acercar el puntero a cada borde, solo si hay imagen en ese sentido.
    const int zone = mouseInside_ ? navZone(mouse_) : -1;
    for (int side = 0; side < 2; ++side) {
        navEnabled_[side] = model.canNavigate[side];
        approach(navAlpha_[side], zone == side && navEnabled_[side] ? 1.0f : 0.0f, kFadeSpeed);
    }

    // Resaltado y pulsación. Con un botón pulsado solo cuenta él (y el control de zoom, aunque el puntero salga).
    UiAction hot = mouseInside_ ? hitTest(mouse_).action : UiAction::None;
    if (pressed_ != UiAction::None)
        hot = pressed_ == UiAction::ZoomSlider || hot == pressed_ ? pressed_ : UiAction::None;
    for (size_t i = 1; i < size_t(UiAction::Count); ++i) {
        const bool over = hot == UiAction(i), down = over && pressed_ == UiAction(i);
        approach(hover_[i], over ? 1.0f : 0.0f, over ? kHoverIn : kHoverOut);
        approach(press_[i], down ? 1.0f : 0.0f, down ? kPressIn : kPressOut);
    }

    // Etiqueta: tras una pausa sobre el botón; ya visible, pasa al botón vecino sin esperar.
    UiAction tip = UiAction::None;
    if (pressed_ == UiAction::None && (hot == UiAction::Fullscreen || hot == UiAction::RotateRight ||
                                       hot == UiAction::FitToggle || hot == UiAction::Info || hot == UiAction::DismissUpdate))
        tip = hot;
    if (tip != tipHover_) {
        tipHover_ = tip;
        tipSince_ = now;
    }
    const bool tipShown = tipHover_ != UiAction::None && (pinned_ || tipAlpha_ > 0 || now - tipSince_ >= kTipDelay);
    if (tipShown)
        tipAction_ = tipHover_;
    approach(tipAlpha_, tipShown ? 1.0f : 0.0f, tipShown ? 10.0f : 14.0f);

    if (toastUntil_ >= 0) {
        if (now >= toastUntil_ + kToastOut)
            toastUntil_ = -1;
        else
            moving |= now - toastStart_ < kToastIn || now > toastUntil_;
    }
    moving_ = moving;
    return moving;
}

double Overlay::nextWake(double now) const {
    double wake = -1;
    const auto consider = [&](double at) {
        if (at > now && (wake < 0 || at - now < wake))
            wake = at - now;
    };
    if (chromeAlpha_ > 0 && !pinned_ && !infoVisible_ && !helpVisible_)
        consider(lastMove_ + kIdleHide);
    if (toastUntil_ >= 0)
        consider(toastUntil_);
    if (tipHover_ != UiAction::None && tipAlpha_ <= 0)
        consider(tipSince_ + kTipDelay);
    return wake;
}

void Overlay::releaseDeviceResources() {
    brush_.reset();
    scrim_.reset();
    dashes_.reset();
    texts_.clear();
    formatsDpi_ = 0;  // formatos y textos se rehacen con la fábrica del dispositivo nuevo
}

void Overlay::ensureResources(ID2D1DeviceContext* dc, IDWriteFactory* dwrite) const {
    if (!brush_)
        THROW_IF_FAILED(dc->CreateSolidColorBrush(D2D1::ColorF(theme_.text), brush_.put()));
    if (!scrim_) {
        // Degradado de las barras flotantes: oscurece (o aclara, en el tema claro) el borde de la imagen lo justo para leer encima.
        const D2D1_GRADIENT_STOP stops[] = {
            {0.0f, D2D1::ColorF(theme_.scrim, 0.72f)}, {0.42f, D2D1::ColorF(theme_.scrim, 0.36f)}, {1.0f, D2D1::ColorF(theme_.scrim, 0.0f)}};
        wil::com_ptr<ID2D1GradientStopCollection> collection;
        THROW_IF_FAILED(dc->CreateGradientStopCollection(stops, UINT32(std::size(stops)), collection.put()));
        THROW_IF_FAILED(dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({0, 0}, {0, 1}), collection.get(),
                                                      scrim_.put()));
    }
    if (!dashes_) {
        wil::com_ptr<ID2D1Factory> factory;
        dc->GetFactory(factory.put());
        factory->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
                                                               D2D1_LINE_JOIN_MITER, 10, D2D1_DASH_STYLE_DASH),
                                   nullptr, 0, dashes_.put());
    }
    const UINT dpi = UINT(scale_ * 96.0f + 0.5f);
    if (titleFormat_ && formatsDpi_ == dpi)
        return;
    formatsDpi_ = dpi;
    dwrite_ = dwrite;
    texts_.clear();  // los textos maquetados dependen de los formatos
    const wchar_t* textFont = PickFont(dwrite, {L"Segoe UI Variable Text", L"Segoe UI"});
    const wchar_t* displayFont = PickFont(dwrite, {L"Segoe UI Variable Display", L"Segoe UI"});
    const wchar_t* iconFont = PickFont(dwrite, {L"Segoe Fluent Icons", L"Segoe MDL2 Assets"});
    const auto make = [&](wil::com_ptr<IDWriteTextFormat>& format, const wchar_t* family, DWRITE_FONT_WEIGHT weight,
                          float size, bool wrap, bool centered = false) {
        format.reset();
        THROW_IF_FAILED(dwrite->CreateTextFormat(family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                 px(size), L"es-es", format.put()));
        format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        if (centered)
            format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        if (!wrap) {
            format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            wil::com_ptr<IDWriteInlineObject> ellipsis;
            if (SUCCEEDED(dwrite->CreateEllipsisTrimmingSign(format.get(), ellipsis.put())))
                format->SetTrimming(&trimming, ellipsis.get());
        }
    };
    make(titleFormat_, textFont, DWRITE_FONT_WEIGHT_SEMI_BOLD, 14.5f, false);
    make(headFormat_, displayFont, DWRITE_FONT_WEIGHT_SEMI_BOLD, 18.0f, false);
    make(smallFormat_, textFont, DWRITE_FONT_WEIGHT_NORMAL, 12.0f, false);
    make(captionFormat_, textFont, DWRITE_FONT_WEIGHT_SEMI_BOLD, 12.0f, false);
    make(bodyFormat_, textFont, DWRITE_FONT_WEIGHT_NORMAL, 13.0f, false);
    make(buttonFormat_, textFont, DWRITE_FONT_WEIGHT_SEMI_BOLD, 13.0f, false);
    make(valueFormat_, textFont, DWRITE_FONT_WEIGHT_NORMAL, 13.0f, true);
    make(cameraFormat_, textFont, DWRITE_FONT_WEIGHT_SEMI_BOLD, 14.0f, true);
    make(hintFormat_, textFont, DWRITE_FONT_WEIGHT_NORMAL, 15.0f, true, true);
    make(iconFormat_, iconFont, DWRITE_FONT_WEIGHT_NORMAL, 18.0f, false, true);
    make(rowIconFormat_, iconFont, DWRITE_FONT_WEIGHT_NORMAL, 16.0f, false, true);
    make(tickFormat_, iconFont, DWRITE_FONT_WEIGHT_NORMAL, 12.0f, false, true);
    make(controlFormat_, textFont, DWRITE_FONT_WEIGHT_NORMAL, 14.0f, false);
    make(strongFormat_, textFont, DWRITE_FONT_WEIGHT_SEMI_BOLD, 14.0f, false);
    make(bigIconFormat_, iconFont, DWRITE_FONT_WEIGHT_NORMAL, 44.0f, false, true);
}

void Overlay::fill(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float radius, UINT32 rgb, float alpha) const {
    brush_->SetColor(D2D1::ColorF(rgb, alpha));
    if (radius > 0)
        dc->FillRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), brush_.get());
    else
        dc->FillRectangle(rect, brush_.get());
}

// Borde interior de 1 px, como las superficies de Windows 11.
void Overlay::stroke(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float radius, UINT32 rgb, float alpha) const {
    brush_->SetColor(D2D1::ColorF(rgb, alpha));
    dc->DrawRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(rect.left + 0.5f, rect.top + 0.5f, rect.right - 0.5f, rect.bottom - 0.5f), radius, radius),
        brush_.get(), 1.0f);
}

// Sombra suave y barata: anillos concéntricos cada vez más tenues, algo caídos. Sin efectos ni texturas intermedias.
void Overlay::shadow(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float radius, float alpha) const {
    constexpr int kLayers = 6;
    brush_->SetColor(D2D1::ColorF(0x000000, theme_.shadow * alpha / kLayers));
    for (int i = 1; i <= kLayers; ++i) {
        const float grow = px(1.6f) * float(i);
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(rect.left - grow, rect.top - grow + px(3), rect.right + grow,
                                                               rect.bottom + grow + px(3)),
                                                   radius + grow, radius + grow),
                                 brush_.get());
    }
}

void Overlay::surface(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float radius, float alpha, float shadowAlpha) const {
    shadow(dc, rect, radius, shadowAlpha * alpha);
    fill(dc, rect, radius, theme_.surface, 0.97f * alpha);
    stroke(dc, rect, radius, theme_.text, 0.09f * alpha);
}

// Devuelve una referencia válida solo hasta la siguiente llamada (el vector puede crecer).
const Overlay::TextEntry& Overlay::entry(std::wstring_view value, IDWriteTextFormat* format, float width, float height,
                                         bool paragraph) const {
    width = std::max(width, 0.0f);
    height = std::max(height, 0.0f);
    for (TextEntry& e : texts_) {
        if (e.format == format && e.paragraph == paragraph && std::fabs(e.width - width) < 0.01f &&
            std::fabs(e.height - height) < 0.01f && e.text == value) {
            e.used = frame_;
            return e;
        }
    }
    TextEntry e{format, width, height, paragraph, std::wstring(value), nullptr, {}, frame_};
    if (SUCCEEDED(dwrite_->CreateTextLayout(e.text.c_str(), UINT32(e.text.size()), format, width, height, e.layout.put()))) {
        if (paragraph) {  // párrafo con ajuste de línea, desde arriba
            e.layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            e.layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        }
        e.layout->GetMetrics(&e.metrics);
    }
    texts_.push_back(std::move(e));
    return texts_.back();
}

void Overlay::text(ID2D1DeviceContext* dc, std::wstring_view value, IDWriteTextFormat* format, const D2D1_RECT_F& rect,
                   UINT32 rgb, float alpha) const {
    const TextEntry& e = entry(value, format, rect.right - rect.left, rect.bottom - rect.top);
    if (!e.layout)
        return;
    brush_->SetColor(D2D1::ColorF(rgb, alpha));
    dc->DrawTextLayout(D2D1::Point2F(rect.left, rect.top), e.layout.get(), brush_.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

float Overlay::lineWidth(std::wstring_view value, IDWriteTextFormat* format, float height) const {
    return entry(value, format, kWide, height).metrics.widthIncludingTrailingWhitespace;
}

float Overlay::line(ID2D1DeviceContext* dc, std::wstring_view value, IDWriteTextFormat* format, float x, float top, float bottom,
                    UINT32 rgb, float alpha) const {
    const TextEntry& e = entry(value, format, kWide, bottom - top);
    if (!e.layout)
        return 0;
    brush_->SetColor(D2D1::ColorF(rgb, alpha));
    dc->DrawTextLayout(D2D1::Point2F(x, top), e.layout.get(), brush_.get());
    return e.metrics.widthIncludingTrailingWhitespace;
}

void Overlay::glyph(ID2D1DeviceContext* dc, const wchar_t* value, IDWriteTextFormat* format, const D2D1_RECT_F& rect,
                    float alpha, float scale) const {
    if (scale == 1.0f) {
        text(dc, value, format, rect, theme_.text, alpha);
        return;
    }
    D2D1_MATRIX_3X2_F before;
    dc->GetTransform(&before);
    dc->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale, D2D1::Point2F((rect.left + rect.right) / 2, (rect.top + rect.bottom) / 2)) *
                     *D2D1::Matrix3x2F::ReinterpretBaseType(&before));
    text(dc, value, format, rect, theme_.text, alpha);
    dc->SetTransform(before);
}

// Botón de icono sin fondo: se resalta al pasar el ratón y se hunde (icono más pequeño y tenue) al pulsarlo.
void Overlay::iconButton(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, UiAction action, const wchar_t* value, float alpha,
                         float textAlpha) const {
    const float h = hover(action), p = press(action);
    const float glow = theme_.tint * (0.09f * h - 0.035f * p);
    if (glow > 0.002f)
        fill(dc, rect, px(6), theme_.text, glow * alpha);
    glyph(dc, value, iconFormat_.get(), rect, (0.86f + 0.10f * h) * (1 - 0.28f * p) * textAlpha, 1 - 0.10f * p);
}

void Overlay::tooltip(ID2D1DeviceContext* dc, const wchar_t* label, const D2D1_RECT_F& anchor, bool above, float alpha) const {
    const float h = px(28), w = lineWidth(label, smallFormat_.get(), h) + px(20);
    const float drift = (1 - EaseOut(alpha)) * px(4);
    const float limit = (above ? contentWidth() : width_) - px(6) - w;
    const float left = std::clamp((anchor.left + anchor.right) / 2 - w / 2, px(6), std::max(px(6), limit));
    const float top = above ? anchor.top - px(8) - h + drift : anchor.bottom + px(8) - drift;
    const D2D1_RECT_F r = D2D1::RectF(left, top, left + w, top + h);
    surface(dc, r, px(5), alpha, 0.24f);
    line(dc, label, smallFormat_.get(), r.left + px(10), r.top, r.bottom, theme_.text, 0.95f * alpha);
}

// Panel de información, al estilo de Configuración de Windows 11: tarjetas agrupadas con un icono por fila.
// No tiene fondo propio: como las barras, deja ver el de la ventana (Mica, o el color liso de la pantalla completa), y
// sus tarjetas son superficies translúcidas con borde fino, alineadas con el margen de los botones de las barras.
// La imagen se recorta en su borde (Scene::right), así que nunca asoma por debajo.
void Overlay::drawInfo(ID2D1DeviceContext* dc, const InfoModel& info) const {
    const D2D1_RECT_F panel = panelRect();
    dc->PushAxisAlignedClip(panel, D2D1_ANTIALIAS_MODE_ALIASED);
    const float left = panel.left + px(kPanelGap), right = panel.right - px(kMargin);
    const float appear = infoOpen();  // se funde mientras desliza
    bool drawing = true;

    // Texto con ajuste de línea en (x, y); devuelve su alto.
    const auto paragraph = [&](const std::wstring& value, IDWriteTextFormat* format, float x, float y, float w, float alpha) {
        if (value.empty())
            return 0.0f;
        const TextEntry& e = entry(value, format, w, px(400), true);
        if (!e.layout)
            return 0.0f;
        if (drawing) {
            brush_->SetColor(D2D1::ColorF(theme_.text, alpha * appear));
            dc->DrawTextLayout(D2D1::Point2F(x, y), e.layout.get(), brush_.get());
        }
        return e.metrics.height;
    };
    // Tarjeta: una pasada sin dibujar mide el contenido; luego la superficie y el contenido encima.
    const auto card = [&](float top, auto&& content) {
        drawing = false;
        const float bottom = content(top);
        drawing = true;
        const D2D1_RECT_F r = D2D1::RectF(left, top, right, bottom);
        fill(dc, r, px(8), theme_.card, theme_.cardFill * appear);
        stroke(dc, r, px(8), theme_.text, theme_.cardStroke * appear);
        return content(top);
    };
    const auto divider = [&](float y) {
        if (drawing)
            fill(dc, D2D1::RectF(left + 1, y, right - 1, y + 1), 0, theme_.text, theme_.cardStroke * appear);
    };
    const auto icon = [&](const wchar_t* value, float top, float h) {
        if (drawing)
            text(dc, value, rowIconFormat_.get(), D2D1::RectF(left + px(14), top, left + px(40), top + h), theme_.text, 0.85f * appear);
    };
    const float textLeft = left + px(52), textW = right - px(16) - textLeft;
    // Fila: icono a la izquierda; etiqueta tenue y valor debajo.
    const auto row = [&](const InfoRow& r, float y) {
        const float top = y + px(9);
        float h = paragraph(r.key, smallFormat_.get(), textLeft, top, textW, 0.62f);
        h += paragraph(r.value, valueFormat_.get(), textLeft, top + h + px(1), textW, 0.95f) + px(1);
        icon(r.glyph, top, h);
        return top + h + px(9);
    };
    const auto rows = [&](const std::vector<InfoRow>& list, float y, bool dividerFirst) {
        for (size_t i = 0; i < list.size(); ++i) {
            if (i > 0 || dividerFirst)
                divider(y);
            y = row(list[i], y);
        }
        return y;
    };
    const auto caption = [&](i18n::S s, float y) {
        return y + px(16) + paragraph(i18n::Text(s), captionFormat_.get(), left + px(2), y + px(16), right - left, 0.9f) + px(8);
    };

    // Sin cabecera (el nombre ya está en la barra de título): la posición en la carpeta, a la derecha del primer rótulo.
    // En ventana el primer rótulo queda pegado a la barra de título; en pantalla completa, bajo la barra flotante.
    const float start = panel.top + (titleBar_ ? -px(8) : px(kBarTop) - px(8)) - infoScroll_;
    float y = start;
    if (!info.position.empty()) {
        const float w = lineWidth(info.position, smallFormat_.get(), px(20));
        paragraph(info.position, smallFormat_.get(), right - px(2) - w, y + px(16), w + px(2), 0.62f);
    }

    if (!info.file.empty()) {
        y = caption(i18n::S::RowFile, y);
        y = card(y, [&](float top) { return rows(info.file, top, false); });
    }

    const bool camera = !info.camera.empty() || !info.lens.empty() || !info.exposure.empty() || !info.shot.empty();
    if (!camera && info.exifRead) {  // estado vacío: icono tenue y aviso, sin tarjeta
        y = caption(i18n::S::RowCamera, y);
        const float h = px(64);
        brush_->SetColor(D2D1::ColorF(theme_.text, 0.12f * appear));
        const D2D1_RECT_F r = D2D1::RectF(left + 0.5f, y + 0.5f, right - 0.5f, y + h - 0.5f);
        dc->DrawRoundedRectangle(D2D1::RoundedRect(r, px(8), px(8)), brush_.get(), 1.0f, dashes_.get());
        text(dc, L"", rowIconFormat_.get(), D2D1::RectF(left + px(14), y, left + px(40), y + h), theme_.text, 0.45f * appear);
        text(dc, i18n::Text(i18n::S::NoCamera), smallFormat_.get(), D2D1::RectF(textLeft, y, right - px(16), y + h), theme_.text,
             0.55f * appear);
        y += h;
    }
    if (camera) {
        y = caption(i18n::S::RowCamera, y);
        y = card(y, [&](float top) {
            float yy = top;
            if (!info.camera.empty() || !info.lens.empty()) {  // cámara en grande y objetivo debajo
                const float t = yy + px(12);
                float h = paragraph(info.camera, cameraFormat_.get(), textLeft, t, textW, 0.96f);
                h += paragraph(info.lens, smallFormat_.get(), textLeft, t + h + px(1), textW, 0.62f) + px(1);
                icon(L"", t, h);
                yy = t + h + px(10);
            }
            if (!info.exposure.empty()) {  // fichas de exposición, en tantas líneas como haga falta
                const float chipH = px(26), gap = px(6);
                float x = left + px(16), cy = yy + (yy > top ? 0 : px(12));
                for (const auto& chip : info.exposure) {
                    const float w = lineWidth(chip, smallFormat_.get(), chipH) + px(18);
                    if (x > left + px(16) && x + w > right - px(16)) {
                        x = left + px(16);
                        cy += chipH + gap;
                    }
                    const D2D1_RECT_F r = D2D1::RectF(x, cy, x + w, cy + chipH);
                    x += w + gap;
                    if (!drawing)
                        continue;
                    fill(dc, r, chipH / 2, theme_.text, 0.06f * theme_.tint * appear);
                    stroke(dc, r, chipH / 2, theme_.text, 0.10f * appear);
                    line(dc, chip, smallFormat_.get(), r.left + px(9), r.top, r.bottom, theme_.text, 0.92f * appear);
                }
                yy = cy + chipH + px(12);
            }
            return rows(info.shot, yy, yy > top);
        });
    }
    infoExtent_ = y + px(kMargin) - start;  // alto del contenido: lo que la rueda puede desplazar
    dc->PopAxisAlignedClip();
}

// Rueda sobre el panel: desplaza su contenido si no cabe (y nunca amplía la imagen de al lado).
bool Overlay::onWheel(D2D1_POINT_2F p, float notches) {
    const D2D1_RECT_F r = panelRect();
    if (infoSlide_ <= 0 || p.x < r.left || p.x >= r.right || p.y < r.top || p.y >= r.bottom)
        return false;
    infoScrollTarget_ -= notches * px(72);
    return true;
}

// Sin imagen: icono, indicación y un botón de abrir con el color de énfasis.
void Overlay::drawEmpty(ID2D1DeviceContext* dc) const {
    const float top = contentTop(), bottom = height_ - contentBottom();
    const float cx = width_ / 2;
    const bool roomy = bottom - top >= px(230);
    float y = (top + bottom) / 2 - (roomy ? px(92) : px(48));
    if (roomy) {
        text(dc, L"", bigIconFormat_.get(), D2D1::RectF(cx - px(48), y, cx + px(48), y + px(72)), theme_.text, 0.26f);
        y += px(84);
    }
    const float hintW = std::min(width_ - px(32), px(520));
    text(dc, i18n::Text(i18n::S::Hint), hintFormat_.get(), D2D1::RectF(cx - hintW / 2, y, cx + hintW / 2, y + px(44)), theme_.text, 0.78f);
    y += px(56);

    const wchar_t* label = i18n::Text(i18n::S::HelpOpen);
    const float h = px(34), labelW = lineWidth(label, buttonFormat_.get(), h);
    const float w = px(14) + px(18) + px(8) + labelW + px(18);
    const D2D1_RECT_F r = D2D1::RectF(cx - w / 2, y, cx + w / 2, y + h);
    openRect_ = r;
    const float hot = hover(UiAction::Open), down = press(UiAction::Open);
    fill(dc, r, px(5), theme_.accent, 1.0f);
    if (hot > 0.002f)
        fill(dc, r, px(5), 0xFFFFFF, 0.14f * hot * (1 - down));
    if (down > 0.002f)
        fill(dc, r, px(5), 0x000000, 0.14f * down);
    const float ink = 0.92f - 0.25f * down;
    text(dc, L"", rowIconFormat_.get(), D2D1::RectF(r.left + px(14), r.top, r.left + px(32), r.bottom), theme_.onAccent, ink);
    line(dc, label, buttonFormat_.get(), r.left + px(40), r.top, r.bottom, theme_.onAccent, ink);
}

namespace {
// «→  Espacio  AvPág» → tres teclas; «F / F11, Esc» → teclas con sus separadores.
template <class Piece>
std::vector<Piece> SplitKeys(std::wstring_view s) {
    std::vector<Piece> pieces;
    std::wstring current;
    const auto flush = [&] {
        while (!current.empty() && current.back() == L' ')
            current.pop_back();
        if (!current.empty())
            pieces.push_back({current, true});
        current.clear();
    };
    for (size_t i = 0; i < s.size();) {
        if (s.compare(i, 3, L" / ") == 0) {
            flush();
            pieces.push_back({L"/", false});
            i += 3;
        } else if (s.compare(i, 2, L", ") == 0) {
            flush();
            i += 2;
        } else if (s[i] == L'、') {
            flush();
            ++i;
        } else if (s.compare(i, 2, L"  ") == 0) {
            flush();
            while (i < s.size() && s[i] == L' ')
                ++i;
        } else {
            current += s[i++];
        }
    }
    flush();
    return pieces;
}
}  // namespace

// Atajos de teclado: tarjeta centrada sobre un velo, con cada tecla dibujada como una tecla.
void Overlay::drawHelp(ID2D1DeviceContext* dc, const OverlayModel& model) const {
    using S = i18n::S;
    static const std::pair<S, S> rows[] = {
        {S::KeyNext, S::HelpNext},         {S::KeyPrev, S::HelpPrev},         {S::KeyHomeEnd, S::HelpHomeEnd},
        {S::KeyWheel, S::HelpZoom},        {S::KeyDrag, S::HelpMove},         {S::KeyDouble, S::HelpFit},
        {S::KeyRotate, S::HelpRotate},     {S::KeyFull, S::HelpFull},         {S::KeyInfo, S::HelpInfo},
        {S::KeyDelete, S::HelpDelete},     {S::KeyOpen, S::HelpOpen},         {S::KeyHelp, S::HelpHelp},
    };
    if (helpKeys_.empty()) {
        for (const auto& [keys, action] : rows)
            helpKeys_.push_back(SplitKeys<KeyPiece>(i18n::Text(keys)));
    }
    const float v = helpAlpha_, e = EaseOut(v);
    fill(dc, D2D1::RectF(0, 0, width_, height_), 0, 0x000000, theme_.veil * v);

    const float rowH = px(30), pad = px(24);
    const float cardW = px(480), cardH = px(62) + rowH * float(std::size(rows)) + px(14) + (model.canUpdate ? px(42) : 0);
    // Si no cabe en la ventana se reduce entera; al aparecer crece un poco desde el centro.
    const float fit = std::min({1.0f, (width_ - px(24)) / cardW, (height_ - px(24)) / cardH});
    const float zoom = std::max(0.1f, fit) * (0.95f + 0.05f * e);
    dc->SetTransform(D2D1::Matrix3x2F::Scale(zoom, zoom, D2D1::Point2F(width_ / 2, height_ / 2)));
    const D2D1_RECT_F card = D2D1::RectF((width_ - cardW) / 2, (height_ - cardH) / 2, (width_ + cardW) / 2, (height_ + cardH) / 2);
    surface(dc, card, px(10), v, 0.45f);
    line(dc, i18n::Text(S::HelpTitle), headFormat_.get(), card.left + pad, card.top + px(12), card.top + px(56), theme_.text, 0.96f * v);
    const std::wstring_view version = L"Visor " VISOR_VERSION;
    line(dc, version, smallFormat_.get(), card.right - pad - lineWidth(version, smallFormat_.get(), px(44)), card.top + px(12),
         card.top + px(56), theme_.text, 0.55f * v);

    const float chipH = px(22), gap = px(6);
    float y = card.top + px(62);
    for (size_t i = 0; i < std::size(rows); ++i, y += rowH) {
        if (i > 0)
            fill(dc, D2D1::RectF(card.left + pad, y, card.right - pad, y + 1), 0, theme_.text, 0.05f * v);
        const auto& pieces = helpKeys_[i];
        const auto pieceWidth = [&](const KeyPiece& piece) {
            const float w = lineWidth(piece.text, smallFormat_.get(), chipH);
            return piece.key ? std::max(chipH, w + px(14)) : w;
        };
        float total = 0;
        for (const KeyPiece& piece : pieces)
            total += pieceWidth(piece) + gap;
        float x = card.right - pad - (total - gap);
        text(dc, i18n::Text(rows[i].second), bodyFormat_.get(), D2D1::RectF(card.left + pad, y, x - px(12), y + rowH), theme_.text, 0.92f * v);
        const float top = y + (rowH - chipH) / 2;
        for (const KeyPiece& piece : pieces) {
            const float w = pieceWidth(piece);
            if (piece.key) {
                const D2D1_RECT_F r = D2D1::RectF(x, top, x + w, top + chipH);
                fill(dc, r, px(4), theme_.text, 0.07f * theme_.tint * v);
                stroke(dc, r, px(4), theme_.text, 0.11f * v);
                const float textW = lineWidth(piece.text, smallFormat_.get(), chipH);
                line(dc, piece.text, smallFormat_.get(), x + (w - textW) / 2, top, top + chipH, theme_.text, 0.95f * v);
            } else {
                line(dc, piece.text, smallFormat_.get(), x, top, top + chipH, theme_.text, 0.45f * v);
            }
            x += w + gap;
        }
    }

    // Pie: casilla de la consulta mensual y buscar ahora.
    autoRect_ = checkRect_ = {};
    if (model.canUpdate) {
        // De la tarjeta, que puede estar reducida, a la ventana.
        const auto onScreen = [&](const D2D1_RECT_F& r) {
            const float cx = width_ / 2, cy = height_ / 2;
            return D2D1::RectF(cx + (r.left - cx) * zoom, cy + (r.top - cy) * zoom, cx + (r.right - cx) * zoom, cy + (r.bottom - cy) * zoom);
        };
        fill(dc, D2D1::RectF(card.left + pad, y, card.right - pad, y + 1), 0, theme_.text, 0.12f * v);
        // CheckBox: caja de 20, marca de 12, texto de 14 a 8 de distancia.
        const float top = y + px(9), bottom = top + px(32), box = px(20), boxTop = (top + bottom - box) / 2;
        const D2D1_RECT_F tick = D2D1::RectF(card.left + pad, boxTop, card.left + pad + box, boxTop + box);
        const float hot = hover(UiAction::AutoUpdate), down = press(UiAction::AutoUpdate);
        if (model.autoUpdate) {
            fill(dc, tick, px(4), theme_.accent, (1 - 0.1f * hot - 0.1f * down) * v);
            text(dc, L"\uE73E", tickFormat_.get(), tick, theme_.onAccent, (1 - 0.4f * down) * v);
        } else {
            const bool light = theme_.text == 0;
            fill(dc, tick, px(4), 0x000000, (light ? 0.024f : 0.10f) * v);
            fill(dc, tick, px(4), theme_.text, 0.045f * hot * v);
            stroke(dc, tick, px(4), theme_.text, (light ? 0.447f : 0.545f) * v);
        }
        const wchar_t* label = i18n::Text(S::UpdateAutomatic);
        const float labelLeft = tick.right + px(8);
        const float labelW = line(dc, label, controlFormat_.get(), labelLeft, top, bottom, theme_.text, textPrimary() * v);
        autoRect_ = onScreen(D2D1::RectF(tick.left, top, labelLeft + labelW, bottom));

        // HyperlinkButton: su texto queda alineado con las teclas; el relleno sobresale.
        const wchar_t* now = i18n::Text(S::UpdateCheckNow);
        const D2D1_RECT_F check = D2D1::RectF(card.right - pad - lineWidth(now, controlFormat_.get(), px(32)) - px(11), top,
                                              card.right - pad + px(11), bottom);
        subtleFill(dc, check, UiAction::CheckUpdate, v);
        line(dc, now, controlFormat_.get(), check.left + px(11), top, bottom, theme_.accent, (1 - 0.2f * press(UiAction::CheckUpdate)) * v);
        checkRect_ = onScreen(check);
    }
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
}

// Estilo de WinUI 3 (microsoft-ui-xaml, *_themeresources.xaml): TextFillColorPrimary.
float Overlay::textPrimary() const {
    return theme_.text == 0 ? 0.894f : 1.0f;
}

// SubtleFillColorSecondary al pasar el ratón, Tertiary al pulsar: botones sin fondo.
void Overlay::subtleFill(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, UiAction action, float alpha) const {
    const bool light = theme_.text == 0;
    const float over = light ? 0.035f : 0.059f, pressed = light ? 0.024f : 0.039f;
    const float value = hover(action) * (over + (pressed - over) * press(action));
    if (value > 0.001f)
        fill(dc, rect, px(4), theme_.text, value * alpha);
}

// Hay una versión nueva. Es una InfoBar de WinUI 3 (icono, título, botón de énfasis y aspa) sobre la superficie flotante
// de TeachingTip. Como ella, si no cabe en una línea pasa el botón debajo. Se queda hasta que se elige algo.
void Overlay::drawNotice(ID2D1DeviceContext* dc, const OverlayModel& model) const {
    updateRect_ = dismissRect_ = {};
    noticeHeight_ = 0;
    if (noticeAlpha_ <= 0.01f)
        return;
    const bool light = theme_.text == 0, progress = model.noticeProgress >= 0;
    const float v = noticeAlpha_, row = px(48), control = px(32), closeSize = px(38);
    const float textLeft = px(16 + 16 + 14), textRight = px(16) + closeSize + px(5);  // icono a la izquierda; aspa a la derecha
    const float buttonW = model.noticeButton.empty() ? 0 : lineWidth(model.noticeButton, controlFormat_.get(), control) + px(22);
    const float room = contentWidth() - px(16);
    float textW = lineWidth(model.notice, strongFormat_.get(), row) + px(1);
    if (progress)
        textW = std::max(textW, px(240));  // que no cambie de ancho con cada cifra
    const float inlineW = textLeft + textW + (buttonW > 0 ? px(16) + buttonW : 0) + textRight;
    const bool stacked = buttonW > 0 && inlineW > room;
    const float w = std::min(room, stacked ? std::max(textLeft + textW + textRight, textLeft + buttonW + px(16)) : inlineW);
    const float h = stacked ? px(14 + 20 + 12 + 18) + control : row;
    textW = std::max(0.0f, std::min(textW, w - textLeft - textRight - (buttonW > 0 && !stacked ? px(16) + buttonW : 0)));
    noticeHeight_ = h;

    const float left = std::round((contentWidth() - w) / 2);
    const float bottom = height_ - contentBottom() - px(16) + (1 - EaseOut(v)) * px(16), top = std::round(bottom - h);
    const D2D1_RECT_F card = D2D1::RectF(left, top, left + w, top + h);
    shadow(dc, card, px(8), 0.28f * v);
    fill(dc, card, px(8), light ? 0xF9F9F9 : 0x282828, v);  // SolidBackgroundFillColorTertiary
    stroke(dc, card, px(8), 0x757575, 0.4f * v);            // SurfaceStrokeColorDefault

    // Icono de dos capas: el círculo del color de la gravedad y el símbolo encima.
    const D2D1_RECT_F icon = D2D1::RectF(left + px(12), top, left + px(36), top + row);
    const UINT32 severity = !model.noticeError ? theme_.accent : light ? 0xC42B1C : 0xFF99A4;
    text(dc, L"\uF136", rowIconFormat_.get(), icon, severity, v);
    text(dc, model.noticeError ? L"\uF13D" : L"\uF13F", rowIconFormat_.get(), icon, light ? 0xFFFFFF : 0x000000, v);

    const float textX = left + textLeft;
    text(dc, model.notice, strongFormat_.get(), D2D1::RectF(textX, top, textX + textW, top + (progress ? px(40) : row)), theme_.text,
         textPrimary() * v);
    if (progress) {  // ProgressBar: pista de 1 y avance de 3
        const float cy = std::round(top + px(37));
        fill(dc, D2D1::RectF(textX, cy - px(0.5f), textX + textW, cy + px(0.5f)), px(0.5f), theme_.text, (light ? 0.447f : 0.545f) * v);
        fill(dc, D2D1::RectF(textX, cy - px(1.5f), textX + textW * std::min(1.0f, model.noticeProgress), cy + px(1.5f)), px(1.5f),
             theme_.accent, v);
    }

    dismissRect_ = D2D1::RectF(card.right - px(5) - closeSize, top + px(5), card.right - px(5), top + px(5) + closeSize);
    subtleFill(dc, dismissRect_, UiAction::DismissUpdate, v);
    text(dc, L"\uE711", rowIconFormat_.get(), dismissRect_, theme_.text, textPrimary() * (1 - 0.3f * press(UiAction::DismissUpdate)) * v);

    if (buttonW > 0) {  // AccentButtonStyle
        const float x = stacked ? textX : textX + textW + px(16), y = top + (stacked ? px(14 + 20 + 12) : px(8));
        updateRect_ = D2D1::RectF(x, y, x + buttonW, y + control);
        const float hot = hover(UiAction::Update), down = press(UiAction::Update);
        fill(dc, updateRect_, px(4), theme_.accent, (1 - 0.1f * hot - 0.1f * down) * v);
        if (down < 0.99f) {  // AccentControlElevationBorder: claro, con el canto inferior oscuro; pulsado, sin borde
            stroke(dc, updateRect_, px(4), 0xFFFFFF, 0.08f * (1 - down) * v);
            dc->PushAxisAlignedClip(D2D1::RectF(x, updateRect_.bottom - px(1.5f), updateRect_.right, updateRect_.bottom),
                                    D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            stroke(dc, updateRect_, px(4), 0x000000, (light ? 0.4f : 0.137f) * (1 - down) * v);
            dc->PopAxisAlignedClip();
        }
        line(dc, model.noticeButton, controlFormat_.get(), x + px(11), y, y + control - px(1), theme_.onAccent,
             (1 - (light ? 0.3f : 0.5f) * down) * v);
    }
    if (tipAlpha_ > 0.01f && tipAction_ == UiAction::DismissUpdate)
        tooltip(dc, model.noticeDismiss, dismissRect_, true, tipAlpha_ * v);
}

void Overlay::draw(ID2D1DeviceContext* dc, IDWriteFactory* dwrite, const OverlayModel& model, double now) const {
    ensureResources(dc, dwrite);
    ++frame_;
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    const float a = chromeAlpha_;

    // Barra de carga: siempre visible (aunque la interfaz esté oculta) si la carga se alarga. Un tramo que
    // acelera, se alarga a mitad de camino y frena.
    if (loadingSince_ >= 0 && now - loadingSince_ > kLoadingDelay) {
        const float age = float(now - loadingSince_ - kLoadingDelay);
        const float t = std::fmod(age, 1.5f) / 1.5f;
        const float w = width_ * (0.12f + 0.26f * std::sin(t * kPi));
        const float x = -w + (width_ + w) * (t * t * (3 - 2 * t));
        const float y = titleBar_ ? titleHeight_ : 0;
        fill(dc, D2D1::RectF(std::max(0.0f, x), y, std::min(width_, x + w), y + px(2.5f)), 0, theme_.accent,
             0.95f * std::min(1.0f, age / 0.15f));
    }

    if (!model.hasImage)
        drawEmpty(dc);
    else
        openRect_ = {};

    // Botones laterales anterior / siguiente: entran deslizando desde su borde.
    for (int side = 0; side < 2; ++side) {
        const float v = navAlpha_[side];
        if (v <= 0.01f)
            continue;
        const UiAction action = side == 0 ? UiAction::Previous : UiAction::Next;
        const float h = hover(action), p = press(action);
        const float dx = (1 - EaseOut(v)) * px(10) * (side == 0 ? -1.0f : 1.0f);
        D2D1_RECT_F r = navRect(side);
        r.left += dx;
        r.right += dx;
        shadow(dc, r, px(8), 0.22f * v);
        fill(dc, r, px(8), theme_.surface, (0.82f + 0.14f * h) * v);
        const float glow = theme_.tint * (0.08f * h - 0.04f * p);
        if (glow > 0.002f)
            fill(dc, r, px(8), theme_.text, glow * v);
        stroke(dc, r, px(8), theme_.text, 0.10f * v);
        glyph(dc, side == 0 ? L"" : L"", iconFormat_.get(), r, (0.82f + 0.18f * h) * (1 - 0.28f * p) * v,
              1 - 0.12f * p);
    }

    if (infoSlide_ > 0 && model.hasImage && model.info)
        drawInfo(dc, *model.info);

    // Barras superior (controles, nombre, ventana) e inferior (datos, zoom, pantalla completa): en ventana,
    // siempre visibles sobre Mica y reservando su espacio; en pantalla completa, flotantes sobre un degradado,
    // con fundido y un pequeño deslizamiento.
    const float barAlpha = titleBar_ ? 1.0f : a;
    if (barAlpha > 0.01f) {
        const float textAlpha = barAlpha * (titleBar_ && !active_ ? 0.55f : 1.0f);
        const D2D1_RECT_F bar = barRect(), footer = footerRect();
        const float areaW = titleBar_ ? width_ : contentWidth();
        const float slide = titleBar_ ? 0 : (1 - EaseOut(a)) * px(8);
        if (!titleBar_) {
            scrim_->SetOpacity(a);
            const float topH = bar.bottom * 2.4f, bottomH = px(kBar) * 2.0f;
            scrim_->SetStartPoint(D2D1::Point2F(0, 0));
            scrim_->SetEndPoint(D2D1::Point2F(0, topH));
            dc->FillRectangle(D2D1::RectF(0, 0, width_, topH), scrim_.get());  // a todo el ancho: sin costura con el panel
            scrim_->SetStartPoint(D2D1::Point2F(0, height_));
            scrim_->SetEndPoint(D2D1::Point2F(0, height_ - bottomH));
            dc->FillRectangle(D2D1::RectF(0, height_ - bottomH, width_, height_), scrim_.get());
        }

        dc->SetTransform(D2D1::Matrix3x2F::Translation(0, -slide));
        // Nombre centrado (se desplaza lo justo si no cabe).
        {
            const std::wstring_view title = model.hasImage ? std::wstring_view(model.title) : std::wstring_view(L"Visor");
            const float left = buttonRect(Buttons().size() - 1).right + px(14);
            const float right = (titleBar_ ? captionLeft_ : areaW - px(kMargin)) - px(14);
            if (right > left) {
                const TextEntry& e = entry(title, titleFormat_.get(), right - left, bar.bottom - titleInset_);
                if (e.layout) {
                    const float nameW = std::min(e.metrics.widthIncludingTrailingWhitespace, right - left);
                    const float nameLeft = std::clamp(areaW / 2 - nameW / 2, left, right - nameW);
                    brush_->SetColor(D2D1::ColorF(theme_.text, 0.96f * textAlpha));
                    dc->DrawTextLayout(D2D1::Point2F(nameLeft, titleInset_), e.layout.get(), brush_.get());
                }
            }
        }
        for (size_t i = 0; i < Buttons().size(); ++i) {
            const D2D1_RECT_F r = buttonRect(i);
            if (Buttons()[i].action == UiAction::Info && infoSlide_ > 0) {
                // Panel abierto: el botón queda marcado, con una raya del color de énfasis debajo del icono.
                const float open = infoOpen(), cx = (r.left + r.right) / 2;
                fill(dc, r, px(6), theme_.text, 0.05f * theme_.tint * open * barAlpha);
                fill(dc, D2D1::RectF(cx - px(8) * open, r.bottom - px(4.5f), cx + px(8) * open, r.bottom - px(2)), px(1.25f), theme_.accent,
                     open * textAlpha);
            }
            iconButton(dc, r, Buttons()[i].action, Buttons()[i].glyph, barAlpha, textAlpha);
        }

        // Barra inferior: datos de la imagen a la izquierda; zoom y pantalla completa a la derecha.
        dc->SetTransform(D2D1::Matrix3x2F::Translation(0, slide));
        if (model.hasImage) {
            const D2D1_RECT_F fs = fullscreenRect();
            const float zoomW = lineWidth(model.zoom, smallFormat_.get(), footer.bottom - footer.top);
            const float zoomLeft = fs.left - px(8) - zoomW;
            line(dc, model.zoom, smallFormat_.get(), zoomLeft, footer.top, footer.bottom, theme_.text, 0.85f * textAlpha);

            // Control de zoom (escala logarítmica): pista, tramo recorrido, marca del 100 % y tirador.
            const D2D1_RECT_F sl = zoomSliderRect();
            float detailsRight = zoomLeft;
            if (sl.right > sl.left) {
                detailsRight = sl.left;
                const float half = px(kSliderThumb) / 2, cy = (sl.top + sl.bottom) / 2;
                const float x0 = sl.left + half, x1 = sl.right - half;
                const float tx = x0 + (x1 - x0) * std::clamp(model.zoomT, 0.0f, 1.0f);
                const float sh = hover(UiAction::ZoomSlider), sp = press(UiAction::ZoomSlider);
                fill(dc, D2D1::RectF(x0, cy - px(2), x1, cy + px(2)), px(2), theme_.text, (theme_.track + 0.08f * sh) * textAlpha);
                fill(dc, D2D1::RectF(x0, cy - px(2), tx, cy + px(2)), px(2), theme_.accent, textAlpha);
                if (model.zoom100T >= 0 && model.zoom100T <= 1) {
                    const float mx = x0 + (x1 - x0) * model.zoom100T;
                    fill(dc, D2D1::RectF(mx - 0.5f, cy - px(8), mx + 0.5f, cy - px(4.5f)), 0, theme_.text, 0.5f * textAlpha);
                }
                // Tirador de Windows 11: círculo exterior y punto de acento que crece al pasar el ratón y se
                // encoge al arrastrarlo.
                const D2D1_RECT_F thumb = D2D1::RectF(tx - half, cy - half, tx + half, cy + half);
                fill(dc, thumb, half, theme_.thumb, textAlpha);
                stroke(dc, thumb, half, theme_.text, 0.10f * textAlpha);
                const float dot = px(5.0f + 2.0f * sh - 2.5f * sp);
                fill(dc, D2D1::RectF(tx - dot, cy - dot, tx + dot, cy + dot), dot, theme_.accent, textAlpha);
            }
            text(dc, model.details, smallFormat_.get(),
                 D2D1::RectF(px(kMargin) + px(4), footer.top, std::max(px(kMargin), detailsRight - px(16)), footer.bottom), theme_.text,
                 0.85f * textAlpha);
            iconButton(dc, fs, UiAction::Fullscreen, model.fullscreen ? L"" : L"", barAlpha, textAlpha);
        }
        dc->SetTransform(D2D1::Matrix3x2F::Identity());

        // Etiqueta del botón bajo el cursor.
        if (tipAlpha_ > 0.01f) {
            if (tipAction_ == UiAction::Fullscreen && model.hasImage)
                tooltip(dc, i18n::Text(i18n::S::Fullscreen), fullscreenRect(), true, tipAlpha_ * barAlpha);
            for (size_t i = 0; i < Buttons().size(); ++i) {
                if (Buttons()[i].action == tipAction_)
                    tooltip(dc, i18n::Text(Buttons()[i].label), buttonRect(i), false, tipAlpha_ * barAlpha);
            }
        }
    }

    drawNotice(dc, model);
    if (helpAlpha_ > 0.01f)
        drawHelp(dc, model);

    // Aviso emergente (p. ej. «enviado a la papelera»): sube desde abajo y se desvanece al retirarse.
    if (toastUntil_ >= 0) {
        const float in = pinned_ ? 1.0f : EaseOut(float((now - toastStart_) / kToastIn));
        const float out = now <= toastUntil_ ? 1.0f : float(std::max(0.0, 1.0 - (now - toastUntil_) / kToastOut));
        const float alpha = std::min(1.0f, in * 1.5f) * out;
        const float h = px(38), room = std::max(px(80), contentWidth() - px(32));
        const float w = std::min(room, lineWidth(toast_, bodyFormat_.get(), h) + px(40));
        const float cx = contentWidth() / 2, bottom = height_ - contentBottom() - px(20) + (1 - in) * px(16) - (noticeHeight_ > 0 ? noticeAlpha_ * (noticeHeight_ + px(8)) : 0);
        const D2D1_RECT_F pill = D2D1::RectF(cx - w / 2, bottom - h, cx + w / 2, bottom);
        surface(dc, pill, h / 2, alpha, 0.30f);
        text(dc, toast_, bodyFormat_.get(), D2D1::RectF(pill.left + px(20), pill.top, pill.right - px(18), pill.bottom), theme_.text,
             0.96f * alpha);
    }

    // Textos que llevan dos fotogramas sin usarse (otra imagen, otro zoom): fuera.
    if (texts_.size() > 64)
        std::erase_if(texts_, [&](const TextEntry& e) { return e.used + 1 < frame_; });
}
