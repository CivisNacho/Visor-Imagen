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
constexpr double kLoadingDelay = 0.15;

constexpr UINT32 kChrome = 0x1C1C1C;
constexpr UINT32 kText = 0xFFFFFF;
constexpr UINT32 kAccent = 0x60CDFF;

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
    for (int side = 0; side < 2; ++side) {
        if (navEnabled_[side] && navAlpha_[side] >= 0.3f && inside(navRect(side)))
            return {side == 0 ? UiAction::Previous : UiAction::Next};
    }
    return {};
}

void Overlay::showToast(std::wstring text, double now) {
    toast_ = std::move(text);
    toastUntil_ = now + 2.5;
}

bool Overlay::update(const OverlayModel& model, double now) {
    hasImage_ = model.hasImage;
    const float dt = float(std::clamp(now - lastUpdate_, 0.0, 0.1));
    lastUpdate_ = now;

    const bool hold = pinned_ || infoVisible_ || helpVisible_ || !model.hasImage || (mouseInside_ && overChrome(mouse_));
    const float target = hold || now - lastMove_ < kIdleHide ? 1.0f : 0.0f;
    const float step = kFadeSpeed * dt;
    chromeAlpha_ = target > chromeAlpha_ ? std::min(target, chromeAlpha_ + step) : std::max(target, chromeAlpha_ - step);
    if (pinned_)
        chromeAlpha_ = 1;  // pruebas: sin fundido

    const float infoTarget = infoVisible_ && model.hasImage ? 1.0f : 0.0f;
    if (pinned_)
        infoSlide_ = infoTarget;
    else if (infoTarget > infoSlide_)
        infoSlide_ = std::min(infoTarget, infoSlide_ + kSlideSpeed * dt);
    else
        infoSlide_ = std::max(infoTarget, infoSlide_ - kSlideSpeed * dt);

    if (model.loading && loadingSince_ < 0)
        loadingSince_ = now;
    else if (!model.loading)
        loadingSince_ = -1;

    // Botones laterales: aparecen al acercar el puntero a cada borde, solo si hay imagen en ese sentido.
    const int zone = mouseInside_ ? navZone(mouse_) : -1;
    bool navFading = false;
    for (int side = 0; side < 2; ++side) {
        navEnabled_[side] = model.canNavigate[side];
        const float navTarget = zone == side && navEnabled_[side] ? 1.0f : 0.0f;
        navAlpha_[side] = navTarget > navAlpha_[side] ? std::min(navTarget, navAlpha_[side] + step)
                                                      : std::max(navTarget, navAlpha_[side] - step);
        navFading |= navAlpha_[side] != navTarget;
    }

    const bool fading = chromeAlpha_ != target || infoSlide_ != infoTarget || navFading;
    const bool loadingBar = loadingSince_ >= 0;
    const bool toastFading = toastUntil_ >= 0 && now > toastUntil_ && now < toastUntil_ + 0.3;
    if (toastUntil_ >= 0 && now >= toastUntil_ + 0.3)
        toastUntil_ = -1;
    return fading || loadingBar || toastFading;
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
    return wake;
}

void Overlay::ensureResources(ID2D1DeviceContext* dc, IDWriteFactory* dwrite) const {
    if (!brush_)
        THROW_IF_FAILED(dc->CreateSolidColorBrush(D2D1::ColorF(kText), brush_.put()));
    const UINT dpi = UINT(scale_ * 96.0f + 0.5f);
    if (titleFormat_ && formatsDpi_ == dpi)
        return;
    formatsDpi_ = dpi;
    const wchar_t* textFont = PickFont(dwrite, {L"Segoe UI Variable Text", L"Segoe UI"});
    const wchar_t* iconFont = PickFont(dwrite, {L"Segoe Fluent Icons", L"Segoe MDL2 Assets"});
    const auto make = [&](wil::com_ptr<IDWriteTextFormat>& format, const wchar_t* family, DWRITE_FONT_WEIGHT weight,
                          float size, bool wrap) {
        format.reset();
        THROW_IF_FAILED(dwrite->CreateTextFormat(family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                 px(size), L"es-es", format.put()));
        format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        if (!wrap) {
            format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            const DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            wil::com_ptr<IDWriteInlineObject> ellipsis;
            if (SUCCEEDED(dwrite->CreateEllipsisTrimmingSign(format.get(), ellipsis.put())))
                format->SetTrimming(&trimming, ellipsis.get());
        }
    };
    make(titleFormat_, textFont, DWRITE_FONT_WEIGHT_SEMI_BOLD, 14.5f, false);
    make(subtitleFormat_, textFont, DWRITE_FONT_WEIGHT_NORMAL, 12.0f, false);
    make(smallFormat_, textFont, DWRITE_FONT_WEIGHT_NORMAL, 12.0f, false);
    make(valueFormat_, textFont, DWRITE_FONT_WEIGHT_NORMAL, 13.0f, true);
    make(iconFormat_, iconFont, DWRITE_FONT_WEIGHT_NORMAL, 18.0f, false);
    iconFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    make(rowIconFormat_, iconFont, DWRITE_FONT_WEIGHT_NORMAL, 16.0f, false);
    rowIconFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
}

void Overlay::fill(ID2D1DeviceContext* dc, const D2D1_RECT_F& rect, float radius, UINT32 rgb, float alpha) const {
    brush_->SetColor(D2D1::ColorF(rgb, alpha));
    if (radius > 0)
        dc->FillRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), brush_.get());
    else
        dc->FillRectangle(rect, brush_.get());
}

void Overlay::text(ID2D1DeviceContext* dc, const std::wstring& value, IDWriteTextFormat* format, const D2D1_RECT_F& rect,
                   UINT32 rgb, float alpha) const {
    brush_->SetColor(D2D1::ColorF(rgb, alpha));
    dc->DrawText(value.c_str(), UINT32(value.size()), format, rect, brush_.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

// Panel de información, al estilo de Configuración de Windows 11: cabecera con el nombre y la posición,
// y tarjetas agrupadas (superficie elevada, borde fino, esquinas de 8 px) con un icono por fila.
void Overlay::drawInfo(ID2D1DeviceContext* dc, IDWriteFactory* dwrite, const InfoModel& info) const {
    const D2D1_RECT_F panel = panelRect();
    fill(dc, panel, 0, 0x202020, 1.0f);
    dc->PushAxisAlignedClip(panel, D2D1_ANTIALIAS_MODE_ALIASED);
    const float left = panel.left + px(16), right = panel.right - px(16);
    bool drawing = true;

    // Texto con ajuste de línea en (x, y); devuelve su alto.
    const auto paragraph = [&](const std::wstring& value, IDWriteTextFormat* format, float x, float y, float w, float alpha,
                               DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL, float size = 0) {
        wil::com_ptr<IDWriteTextLayout> layout;
        if (value.empty() || FAILED(dwrite->CreateTextLayout(value.c_str(), UINT32(value.size()), format, w, px(400), layout.put())))
            return 0.0f;
        const DWRITE_TEXT_RANGE all{0, UINT32(value.size())};
        layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        layout->SetFontWeight(weight, all);
        if (size > 0)
            layout->SetFontSize(px(size), all);
        DWRITE_TEXT_METRICS metrics{};
        layout->GetMetrics(&metrics);
        if (drawing) {
            brush_->SetColor(D2D1::ColorF(kText, alpha));
            dc->DrawTextLayout(D2D1::Point2F(x, y), layout.get(), brush_.get());
        }
        return metrics.height;
    };
    const auto measure = [&](const std::wstring& value) {
        wil::com_ptr<IDWriteTextLayout> layout;
        DWRITE_TEXT_METRICS metrics{};
        if (SUCCEEDED(dwrite->CreateTextLayout(value.c_str(), UINT32(value.size()), smallFormat_.get(), px(1000), px(20), layout.put())))
            layout->GetMetrics(&metrics);
        return metrics.widthIncludingTrailingWhitespace;
    };
    // Tarjeta: una pasada sin dibujar mide el contenido; luego la superficie y el contenido encima.
    const auto card = [&](float top, auto&& content) {
        drawing = false;
        const float bottom = content(top);
        drawing = true;
        const D2D1_RECT_F r = D2D1::RectF(left, top, right, bottom);
        fill(dc, r, px(8), 0x2B2B2B, 1.0f);
        brush_->SetColor(D2D1::ColorF(kText, 0.08f));
        dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + 0.5f, r.top + 0.5f, r.right - 0.5f, r.bottom - 0.5f), px(8), px(8)),
                                 brush_.get(), 1.0f);
        return content(top);
    };
    const auto divider = [&](float y) {
        if (drawing)
            fill(dc, D2D1::RectF(left, y, right, y + 1), 0, 0x000000, 0.35f);
    };
    const auto icon = [&](const wchar_t* glyph, float top, float h) {
        if (drawing)
            text(dc, glyph, rowIconFormat_.get(), D2D1::RectF(left + px(14), top, left + px(40), top + h), kText, 0.85f);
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
        return y + px(16) + paragraph(i18n::Text(s), smallFormat_.get(), left + px(2), y + px(16), right - left, 0.9f,
                                      DWRITE_FONT_WEIGHT_SEMI_BOLD) + px(8);
    };

    // Sin cabecera (el nombre ya está en la barra de título): la posición en la carpeta, a la derecha del primer rótulo.
    float y = panel.top - px(4);
    if (!info.position.empty()) {
        const float w = measure(info.position);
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
        brush_->SetColor(D2D1::ColorF(kText, 0.10f));
        const D2D1_RECT_F r = D2D1::RectF(left + 0.5f, y + 0.5f, right - 0.5f, y + h - 0.5f);
        wil::com_ptr<ID2D1StrokeStyle> dashes;
        wil::com_ptr<ID2D1Factory> factory;
        dc->GetFactory(factory.put());
        factory->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
                                                               D2D1_LINE_JOIN_MITER, 10, D2D1_DASH_STYLE_DASH), nullptr, 0, dashes.put());
        dc->DrawRoundedRectangle(D2D1::RoundedRect(r, px(8), px(8)), brush_.get(), 1.0f, dashes.get());
        text(dc, L"", rowIconFormat_.get(), D2D1::RectF(left + px(14), y, left + px(40), y + h), kText, 0.45f);
        text(dc, i18n::Text(i18n::S::NoCamera), smallFormat_.get(), D2D1::RectF(textLeft, y, right - px(16), y + h), kText, 0.55f);
    }
    if (camera) {
        y = caption(i18n::S::RowCamera, y);
        y = card(y, [&](float top) {
            float yy = top;
            if (!info.camera.empty() || !info.lens.empty()) {  // cámara en grande y objetivo debajo
                const float t = yy + px(12);
                float h = paragraph(info.camera, valueFormat_.get(), textLeft, t, textW, 0.96f, DWRITE_FONT_WEIGHT_SEMI_BOLD, 14);
                h += paragraph(info.lens, smallFormat_.get(), textLeft, t + h + px(1), textW, 0.62f) + px(1);
                icon(L"", t, h);
                yy = t + h + px(10);
            }
            if (!info.exposure.empty()) {  // fichas de exposición, en tantas líneas como haga falta
                const float chipH = px(26), gap = px(6);
                float x = left + px(16), cy = yy + (yy > top ? 0 : px(12));
                for (const auto& chip : info.exposure) {
                    const float w = measure(chip) + px(18);
                    if (x > left + px(16) && x + w > right - px(16)) {
                        x = left + px(16);
                        cy += chipH + gap;
                    }
                    const D2D1_RECT_F r = D2D1::RectF(x, cy, x + w, cy + chipH);
                    x += w + gap;
                    if (!drawing)
                        continue;
                    fill(dc, r, chipH / 2, kText, 0.06f);
                    brush_->SetColor(D2D1::ColorF(kText, 0.10f));
                    dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + 0.5f, r.top + 0.5f, r.right - 0.5f, r.bottom - 0.5f),
                                                               chipH / 2, chipH / 2), brush_.get(), 1.0f);
                    text(dc, chip, smallFormat_.get(), D2D1::RectF(r.left + px(9), r.top, r.right, r.bottom), kText, 0.92f);
                }
                yy = cy + chipH + px(12);
            }
            return rows(info.shot, yy, yy > top);
        });
    }
    dc->PopAxisAlignedClip();
}

void Overlay::draw(ID2D1DeviceContext* dc, IDWriteFactory* dwrite, const OverlayModel& model, double now) const {
    ensureResources(dc, dwrite);
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    const float a = chromeAlpha_;
    const Hit hover = mouseInside_ ? hitTest(mouse_) : Hit{};

    // Barra de carga: siempre visible (aunque la interfaz esté oculta) si la carga se alarga.
    if (loadingSince_ >= 0 && now - loadingSince_ > kLoadingDelay) {
        const float y = titleBar_ ? titleHeight_ : a > 0.01f ? px(kBarTop) * a : 0;
        const float t = float(std::fmod(now - loadingSince_, 1.2) / 1.2);
        const float w = width_ * 0.3f;
        const float x = -w + (width_ + w) * t;
        fill(dc, D2D1::RectF(std::max(0.0f, x), y, std::min(width_, x + w), y + px(3)), 0, kAccent, 0.9f);
    }

    // Botones laterales anterior / siguiente.
    for (int side = 0; side < 2; ++side) {
        if (navAlpha_[side] <= 0.01f)
            continue;
        const D2D1_RECT_F r = navRect(side);
        const bool hot = hover.action == (side == 0 ? UiAction::Previous : UiAction::Next);
        fill(dc, r, px(8), hot ? 0x383838 : 0x2B2B2B, (hot ? 0.96f : 0.85f) * navAlpha_[side]);
        brush_->SetColor(D2D1::ColorF(kText, 0.10f * navAlpha_[side]));  // borde de 1 px, como las superficies de Windows 11
        dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + 0.5f, r.top + 0.5f, r.right - 0.5f, r.bottom - 0.5f), px(8), px(8)),
                                 brush_.get(), 1.0f);
        text(dc, side == 0 ? L"" : L"", iconFormat_.get(), r, kText, navAlpha_[side]);
    }

    if (infoSlide_ > 0 && model.hasImage)
        drawInfo(dc, dwrite, model.info);

    // Barras superior (controles, nombre, ventana) e inferior (datos, zoom, pantalla completa): en ventana,
    // siempre visibles sobre Mica y reservando su espacio; en pantalla completa, flotantes y con fundido.
    const float barAlpha = titleBar_ ? 1.0f : a;
    if (barAlpha > 0.01f) {
        const float textAlpha = barAlpha * (titleBar_ && !active_ ? 0.55f : 1.0f);
        const D2D1_RECT_F bar = barRect(), footer = footerRect();
        if (!titleBar_) {
            fill(dc, bar, 0, kChrome, 0.82f * a);
            fill(dc, footer, 0, kChrome, 0.82f * a);
        }

        // Nombre centrado en la ventana (se desplaza lo justo si no cabe).
        {
            const std::wstring title = model.hasImage ? model.title : L"Visor";
            const float left = buttonRect(Buttons().size() - 1).right + px(14);
            const float right = (titleBar_ ? captionLeft_ : width_ - px(kMargin)) - px(14);
            wil::com_ptr<IDWriteTextLayout> layout;
            if (right > left && SUCCEEDED(dwrite->CreateTextLayout(title.c_str(), UINT32(title.size()), titleFormat_.get(),
                                                                   right - left, bar.bottom, layout.put()))) {
                DWRITE_TEXT_METRICS metrics{};
                layout->GetMetrics(&metrics);
                const float nameW = std::min(metrics.widthIncludingTrailingWhitespace, right - left);
                const float nameLeft = std::clamp(width_ / 2 - nameW / 2, left, right - nameW);
                text(dc, title, titleFormat_.get(), D2D1::RectF(nameLeft, titleInset_, nameLeft + nameW + px(2), bar.bottom), kText,
                     0.96f * textAlpha);
            }
        }

        const auto button = [&](const D2D1_RECT_F& r, bool hot, const wchar_t* glyph,
                                UINT32 hotColor = kText, float hotAlpha = 0.1f) {
            if (hot)
                fill(dc, r, px(6), hotColor, hotAlpha * barAlpha);
            text(dc, glyph, iconFormat_.get(), r, kText, 0.92f * textAlpha);
        };
        for (size_t i = 0; i < Buttons().size(); ++i)
            button(buttonRect(i), hover.action == Buttons()[i].action, Buttons()[i].glyph);

        // Barra inferior: datos de la imagen a la izquierda; zoom y pantalla completa a la derecha.
        if (model.hasImage) {
            const D2D1_RECT_F fs = fullscreenRect();
            const auto measure = [&](const std::wstring& value) {
                wil::com_ptr<IDWriteTextLayout> layout;
                DWRITE_TEXT_METRICS metrics{};
                if (SUCCEEDED(dwrite->CreateTextLayout(value.c_str(), UINT32(value.size()), smallFormat_.get(), px(2000),
                                                       footer.bottom - footer.top, layout.put())))
                    layout->GetMetrics(&metrics);
                return metrics.widthIncludingTrailingWhitespace;
            };
            const float zoomW = measure(model.zoom);
            const float zoomLeft = fs.left - px(8) - zoomW;
            text(dc, model.zoom, smallFormat_.get(), D2D1::RectF(zoomLeft, footer.top, fs.left - px(6), footer.bottom), kText,
                 0.85f * textAlpha);

            // Control de zoom (escala logarítmica): pista, tramo recorrido, marca del 100 % y tirador.
            const D2D1_RECT_F sl = zoomSliderRect();
            float detailsRight = zoomLeft;
            if (sl.right > sl.left) {
                detailsRight = sl.left;
                const float half = px(kSliderThumb) / 2, cy = (sl.top + sl.bottom) / 2;
                const float x0 = sl.left + half, x1 = sl.right - half;
                const float tx = x0 + (x1 - x0) * std::clamp(model.zoomT, 0.0f, 1.0f);
                const bool active = hover.action == UiAction::ZoomSlider;
                fill(dc, D2D1::RectF(x0, cy - px(2), x1, cy + px(2)), px(2), kText, 0.35f * textAlpha);
                fill(dc, D2D1::RectF(x0, cy - px(2), tx, cy + px(2)), px(2), kAccent, textAlpha);
                if (model.zoom100T >= 0 && model.zoom100T <= 1) {
                    const float mx = x0 + (x1 - x0) * model.zoom100T;
                    fill(dc, D2D1::RectF(mx - 0.5f, cy - px(7), mx + 0.5f, cy - px(4)), 0, kText, 0.5f * textAlpha);
                }
                // Tirador de Windows 11: círculo exterior y punto de acento que crece al pasar el ratón.
                fill(dc, D2D1::RectF(tx - half, cy - half, tx + half, cy + half), half, 0x454545, textAlpha);
                const float dot = px(active ? 7.0f : 5.0f);
                fill(dc, D2D1::RectF(tx - dot, cy - dot, tx + dot, cy + dot), dot, kAccent, textAlpha);
            }
            text(dc, model.details, smallFormat_.get(),
                 D2D1::RectF(px(kMargin) + px(4), footer.top, std::max(px(kMargin), detailsRight - px(16)), footer.bottom), kText,
                 0.85f * textAlpha);
            const bool hot = hover.action == UiAction::Fullscreen;
            button(fs, hot, model.fullscreen ? L"" : L"");
            if (hot) {
                const std::wstring label = i18n::Text(i18n::S::Fullscreen);
                const float w = px(8) + float(label.size()) * px(6.6f);
                const D2D1_RECT_F pill = D2D1::RectF(fs.right - w, fs.top - px(34), fs.right, fs.top - px(8));
                fill(dc, pill, px(6), 0x2B2B2B, 0.95f * barAlpha);
                text(dc, label, smallFormat_.get(), D2D1::RectF(pill.left + px(8), pill.top, pill.right - px(4), pill.bottom), kText,
                     0.95f * barAlpha);
            }
        }

        // Etiqueta del botón bajo el cursor.
        for (size_t i = 0; i < Buttons().size(); ++i) {
            if (hover.action != Buttons()[i].action)
                continue;
            const std::wstring label = i18n::Text(Buttons()[i].label);
            const D2D1_RECT_F r = buttonRect(i);
            const float w = px(8) + float(label.size()) * px(6.6f);
            const float left = std::max(px(6), (r.left + r.right) / 2 - w / 2);
            const D2D1_RECT_F pill = D2D1::RectF(left, r.bottom + px(8), left + w, r.bottom + px(34));
            fill(dc, pill, px(6), 0x2B2B2B, 0.95f * barAlpha);
            text(dc, label, smallFormat_.get(), D2D1::RectF(pill.left + px(8), pill.top, pill.right - px(4), pill.bottom), kText,
                 0.95f * barAlpha);
        }
    }

    // Atajos de teclado.
    if (helpVisible_) {
        using S = i18n::S;
        static const std::pair<S, S> rows[] = {
            {S::KeyNext, S::HelpNext},         {S::KeyPrev, S::HelpPrev},         {S::KeyHomeEnd, S::HelpHomeEnd},
            {S::KeyWheel, S::HelpZoom},        {S::KeyDrag, S::HelpMove},         {S::KeyDouble, S::HelpFit},
            {S::KeyRotate, S::HelpRotate},     {S::KeyFull, S::HelpFull},         {S::KeyInfo, S::HelpInfo},
            {S::KeyDelete, S::HelpDelete},     {S::KeyOpen, S::HelpOpen},         {S::KeyHelp, S::HelpHelp},
        };
        const float rowH = px(26);
        const float cardW = px(440), cardH = px(56) + rowH * float(std::size(rows));
        const D2D1_RECT_F card = D2D1::RectF((width_ - cardW) / 2, (height_ - cardH) / 2, (width_ + cardW) / 2, (height_ + cardH) / 2);
        fill(dc, card, px(10), kChrome, 0.95f);
        text(dc, i18n::Text(S::HelpTitle), titleFormat_.get(),
             D2D1::RectF(card.left + px(20), card.top + px(10), card.right, card.top + px(40)), kText, 0.96f);
        float y = card.top + px(46);
        for (const auto& [keys, action] : rows) {
            text(dc, i18n::Text(keys), smallFormat_.get(), D2D1::RectF(card.left + px(20), y, card.left + px(210), y + rowH), kAccent, 0.95f);
            text(dc, i18n::Text(action), smallFormat_.get(), D2D1::RectF(card.left + px(215), y, card.right - px(16), y + rowH), kText, 0.9f);
            y += rowH;
        }
    }

    // Aviso emergente (p. ej. «enviado a la papelera»).
    if (toastUntil_ >= 0) {
        const float alpha = now <= toastUntil_ ? 1.0f : float(std::max(0.0, 1.0 - (now - toastUntil_) / 0.3));
        const float w = px(32) + float(toast_.size()) * px(7.0f);
        const float bottom = height_ - contentBottom() - px(16);
        const D2D1_RECT_F pill = D2D1::RectF((width_ - w) / 2, bottom - px(36), (width_ + w) / 2, bottom);
        fill(dc, pill, px(18), 0x2B2B2B, 0.95f * alpha);
        text(dc, toast_, smallFormat_.get(), D2D1::RectF(pill.left + px(16), pill.top, pill.right - px(12), pill.bottom), kText, alpha);
    }
}
