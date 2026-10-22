#include "ui/Overlay.h"

#include "render/GpuImage.h"
#include "view/Orientation.h"

#include <wil/result.h>

#include <algorithm>
#include <cmath>

namespace {

// Medidas en DIP (se escalan con el DPI).
constexpr float kBar = 52, kButton = 40, kButtonGap = 2, kMargin = 12;
constexpr float kStrip = 104, kThumbW = 104, kThumbH = 72, kThumbGap = 8;
constexpr float kPanel = 320;
constexpr double kIdleHide = 2.0;   // segundos sin mover el ratón hasta ocultarse
constexpr float kFadeSpeed = 8.0f;  // ~125 ms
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
        {UiAction::Previous, L"", L"Anterior (←)", false},
        {UiAction::Next, L"", L"Siguiente (→)", false},
        {UiAction::RotateLeft, L"", L"Girar a la izquierda (Mayús+R)", true},
        {UiAction::RotateRight, L"", L"Girar a la derecha (R)", false},
        {UiAction::FitToggle, L"", L"Ajustar ↔ 100 % (doble clic)", false},
        {UiAction::Delete, L"", L"Enviar a la papelera (Supr)", false},
        {UiAction::Info, L"", L"Información (I)", false},
        {UiAction::Help, L"", L"Atajos de teclado (F1)", false},
        {UiAction::Fullscreen, L"", L"Pantalla completa (F11)", false},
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

void Overlay::setTitleBar(float height, float buttonsLeft) {
    titleBar_ = height > 0;
    titleHeight_ = height;
    captionLeft_ = buttonsLeft;
}

D2D1_RECT_F Overlay::barRect() const {
    return D2D1::RectF(0, 0, width_, titleBar_ ? titleHeight_ : px(kBar));
}

D2D1_RECT_F Overlay::stripRect() const {
    return D2D1::RectF(0, height_ - px(kStrip), width_, height_);
}

D2D1_RECT_F Overlay::panelRect() const {
    const float top = titleBar_ ? titleHeight_ + px(kMargin) : px(kBar + kMargin);
    return D2D1::RectF(width_ - px(kPanel + kMargin), top, width_ - px(kMargin), height_ - px(kStrip + kMargin));
}

D2D1_RECT_F Overlay::buttonRect(size_t i) const {
    const size_t count = Buttons().size();
    if (titleBar_) {
        // En la barra de título: botones de la altura de la barra, pegados a los de sistema.
        const float w = px(kButton + 4);
        const float right = captionLeft_ - px(6);
        const float x = right - count * w + i * w;
        return D2D1::RectF(x, 0, x + w, titleHeight_);
    }
    const float total = count * px(kButton) + (count - 1) * px(kButtonGap);
    const float x = width_ - px(kMargin) - total + i * (px(kButton) + px(kButtonGap));
    const float y = (px(kBar) - px(kButton)) / 2;
    return D2D1::RectF(x, y, x + px(kButton), y + px(kButton));
}

D2D1_RECT_F Overlay::thumbRect(size_t slot, size_t currentSlot) const {
    const float step = px(kThumbW + kThumbGap);
    const float x = width_ / 2 - px(kThumbW) / 2 + (float(slot) - float(currentSlot)) * step;
    const float y = height_ - px(kStrip) + (px(kStrip) - px(kThumbH)) / 2;
    return D2D1::RectF(x, y, x + px(kThumbW), y + px(kThumbH));
}

size_t Overlay::stripCapacity() const {
    // Impar, con la actual en el centro.
    const size_t fit = size_t(std::max(0.0f, (width_ - px(2 * kMargin)) / px(kThumbW + kThumbGap)));
    if (fit == 0)
        return 1;
    return fit % 2 ? fit : fit - 1;
}

bool Overlay::overChrome(D2D1_POINT_2F p) const {
    const auto inside = [&](const D2D1_RECT_F& r) { return p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom; };
    return (!titleBar_ && inside(barRect())) || (stripSlots_ > 0 && inside(stripRect())) || (infoVisible_ && inside(panelRect()));
}

bool Overlay::onMouseMove(D2D1_POINT_2F point, double now) {
    const bool wasHidden = chromeAlpha_ < 0.99f;
    const Hit before = hitTest(mouse_);
    mouse_ = point;
    mouseInside_ = true;
    lastMove_ = now;
    const Hit after = hitTest(point);
    return wasHidden || before.action != after.action || before.index != after.index;
}

bool Overlay::onMouseLeave() {
    mouseInside_ = false;
    mouse_ = {-1, -1};
    lastMove_ = -100;
    return true;
}

Overlay::Hit Overlay::hitTest(D2D1_POINT_2F p) const {
    const auto inside = [&](const D2D1_RECT_F& r) { return p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom; };
    // Los botones de la barra de título están siempre; lo demás, solo con la interfaz visible.
    if (titleBar_ || chromeAlpha_ >= 0.5f) {
        for (size_t i = 0; i < Buttons().size(); ++i) {
            if (inside(buttonRect(i)))
                return {Buttons()[i].action, 0};
        }
    }
    if (chromeAlpha_ < 0.5f)
        return {};
    for (size_t i = 0; i < stripIndices_.size(); ++i) {
        if (inside(thumbRect(i, stripCurrent_)))
            return {UiAction::Thumbnail, stripIndices_[i]};
    }
    return {};
}

void Overlay::showToast(std::wstring text, double now) {
    toast_ = std::move(text);
    toastUntil_ = now + 2.5;
}

bool Overlay::update(const OverlayModel& model, double now) {
    const float dt = float(std::clamp(now - lastUpdate_, 0.0, 0.1));
    lastUpdate_ = now;

    // La tira guarda los índices para el hit-test.
    stripIndices_.clear();
    stripCurrent_ = 0;
    for (size_t i = 0; i < model.strip.size(); ++i) {
        stripIndices_.push_back(model.strip[i].index);
        if (model.strip[i].current)
            stripCurrent_ = i;
    }
    stripSlots_ = model.strip.size();

    const bool hold = pinned_ || infoVisible_ || helpVisible_ || !model.hasImage || (mouseInside_ && overChrome(mouse_));
    const float target = hold || now - lastMove_ < kIdleHide ? 1.0f : 0.0f;
    const float step = kFadeSpeed * dt;
    chromeAlpha_ = target > chromeAlpha_ ? std::min(target, chromeAlpha_ + step) : std::max(target, chromeAlpha_ - step);
    if (pinned_)
        chromeAlpha_ = 1;  // pruebas: sin fundido

    if (model.loading && loadingSince_ < 0)
        loadingSince_ = now;
    else if (!model.loading)
        loadingSince_ = -1;

    const bool fading = chromeAlpha_ != target;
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
    make(iconFormat_, iconFont, DWRITE_FONT_WEIGHT_NORMAL, 16.0f, false);
    iconFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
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

void Overlay::draw(ID2D1DeviceContext* dc, IDWriteFactory* dwrite, const OverlayModel& model, double now) const {
    ensureResources(dc, dwrite);
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    const float a = chromeAlpha_;
    const Hit hover = mouseInside_ ? hitTest(mouse_) : Hit{};

    // Barra de carga: siempre visible (aunque la interfaz esté oculta) si la carga se alarga.
    if (loadingSince_ >= 0 && now - loadingSince_ > kLoadingDelay) {
        const float y = titleBar_ ? titleHeight_ : a > 0.01f ? px(kBar) * a : 0;
        const float t = float(std::fmod(now - loadingSince_, 1.2) / 1.2);
        const float w = width_ * 0.3f;
        const float x = -w + (width_ + w) * t;
        fill(dc, D2D1::RectF(std::max(0.0f, x), y, std::min(width_, x + w), y + px(3)), 0, kAccent, 0.9f);
    }

    // Barra con nombre, datos y botones: en ventana, integrada en la barra de título (siempre visible,
    // sobre Mica, junto a minimizar/maximizar/cerrar); en pantalla completa, flotante y con fundido.
    const float barAlpha = titleBar_ ? 1.0f : a;
    if (barAlpha > 0.01f) {
        const float textAlpha = barAlpha * (titleBar_ && !active_ ? 0.55f : 1.0f);
        const D2D1_RECT_F bar = barRect();
        if (!titleBar_)
            fill(dc, bar, 0, kChrome, 0.82f * a);
        const float textRight = buttonRect(0).left - px(16);
        if (titleBar_) {
            // Una sola línea: nombre y, atenuados, los datos.
            const std::wstring title = model.hasImage ? model.title : L"Visor";
            wil::com_ptr<IDWriteTextLayout> layout;
            const float avail = std::max(0.0f, textRight - px(14));
            if (SUCCEEDED(dwrite->CreateTextLayout(title.c_str(), UINT32(title.size()), titleFormat_.get(), avail,
                                                   bar.bottom, layout.put()))) {
                DWRITE_TEXT_METRICS metrics{};
                layout->GetMetrics(&metrics);
                text(dc, title, titleFormat_.get(), D2D1::RectF(px(14), 0, textRight, bar.bottom), kText, 0.96f * textAlpha);
                const float subLeft = px(14) + metrics.width + px(12);
                if (model.hasImage && subLeft < textRight)
                    text(dc, model.subtitle, subtitleFormat_.get(), D2D1::RectF(subLeft, 0, textRight, bar.bottom), kText,
                         0.6f * textAlpha);
            }
        } else if (model.hasImage) {
            text(dc, model.title, titleFormat_.get(), D2D1::RectF(px(16), px(6), textRight, px(28)), kText, 0.96f * a);
            text(dc, model.subtitle, subtitleFormat_.get(), D2D1::RectF(px(16), px(27), textRight, px(46)), kText, 0.62f * a);
        } else {
            text(dc, L"Visor", titleFormat_.get(), D2D1::RectF(px(16), 0, textRight, px(kBar)), kText, 0.96f * a);
        }
        for (size_t i = 0; i < Buttons().size(); ++i) {
            const Button& button = Buttons()[i];
            const D2D1_RECT_F r = buttonRect(i);
            if (hover.action == button.action)
                fill(dc, r, titleBar_ ? 0 : px(6), kText, (titleBar_ ? 0.08f : 0.12f) * barAlpha);
            const wchar_t* glyph = button.action == UiAction::Fullscreen && model.fullscreen ? L"" : button.glyph;
            if (button.mirrored) {  // el giro a la izquierda es el mismo icono reflejado
                const float cx = (r.left + r.right) / 2;
                dc->SetTransform(D2D1::Matrix3x2F::Scale(-1, 1, D2D1::Point2F(cx, 0)));
            }
            text(dc, glyph, iconFormat_.get(), r, kText, 0.92f * textAlpha);
            dc->SetTransform(D2D1::Matrix3x2F::Identity());
        }

        // Etiqueta del botón bajo el cursor.
        for (size_t i = 0; i < Buttons().size(); ++i) {
            if (hover.action != Buttons()[i].action)
                continue;
            const std::wstring label = Buttons()[i].label;
            const D2D1_RECT_F r = buttonRect(i);
            const float w = px(8) + float(label.size()) * px(6.6f);
            const float right = std::min(width_ - px(6), (r.left + r.right) / 2 + w / 2);
            const D2D1_RECT_F pill = D2D1::RectF(right - w, r.bottom + px(8), right, r.bottom + px(34));
            fill(dc, pill, px(6), 0x2B2B2B, 0.95f * barAlpha);
            text(dc, label, smallFormat_.get(), D2D1::RectF(pill.left + px(8), pill.top, pill.right - px(4), pill.bottom), kText,
                 0.95f * barAlpha);
        }
    }

    if (a > 0.01f) {
        // Tira de miniaturas, con la actual en el centro.
        if (!model.strip.empty()) {
            fill(dc, stripRect(), 0, kChrome, 0.82f * a);
            for (size_t i = 0; i < model.strip.size(); ++i) {
                const ThumbnailSlot& slot = model.strip[i];
                const D2D1_RECT_F box = thumbRect(i, stripCurrent_);
                if (box.right < 0 || box.left > width_)
                    continue;
                fill(dc, box, px(6), kText, 0.06f * a);
                if (slot.image) {
                    // Encaja la miniatura (orientada) en la caja, sin recortar.
                    const auto& info = slot.image->info();
                    const bool swap = info.orientation >= 5;
                    const float w = float(swap ? info.height : info.width), h = float(swap ? info.width : info.height);
                    const float s = std::min((box.right - box.left - px(4)) / w, (box.bottom - box.top - px(4)) / h);
                    const auto m = D2D1::Matrix3x2F::Translation(-float(info.width) / 2, -float(info.height) / 2) *
                                   OrientationMatrix(info.orientation) * D2D1::Matrix3x2F::Scale(s, s) *
                                   D2D1::Matrix3x2F::Translation((box.left + box.right) / 2, (box.top + box.bottom) / 2);
                    dc->SetTransform(m);
                    const auto dest = D2D1::RectF(0, 0, float(info.width), float(info.height));
                    dc->DrawBitmap(slot.image->levelFor(s), &dest, a, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, nullptr,
                                   nullptr);
                    dc->SetTransform(D2D1::Matrix3x2F::Identity());
                }
                if (slot.current || (hover.action == UiAction::Thumbnail && hover.index == slot.index)) {
                    brush_->SetColor(D2D1::ColorF(slot.current ? kAccent : kText, (slot.current ? 1.0f : 0.5f) * a));
                    const float inset = px(1);
                    dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(box.left + inset, box.top + inset, box.right - inset,
                                                                           box.bottom - inset),
                                                               px(6), px(6)),
                                             brush_.get(), px(2));
                }
            }
        }

    }

    // Panel de información.
    if (infoVisible_ && model.hasImage) {
        const D2D1_RECT_F panel = panelRect();
        fill(dc, panel, px(8), kChrome, 0.9f);
        float y = panel.top + px(12);
        for (const auto& [key, value] : model.info) {
            if (y > panel.bottom - px(30))
                break;
            text(dc, key, smallFormat_.get(), D2D1::RectF(panel.left + px(16), y, panel.right - px(16), y + px(18)), kText, 0.55f);
            y += px(18);
            wil::com_ptr<IDWriteTextLayout> layout;
            if (SUCCEEDED(dwrite->CreateTextLayout(value.c_str(), UINT32(value.size()), valueFormat_.get(),
                                                   panel.right - panel.left - px(32), px(200), layout.put()))) {
                layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
                DWRITE_TEXT_METRICS metrics{};
                layout->GetMetrics(&metrics);
                brush_->SetColor(D2D1::ColorF(kText, 0.95f));
                dc->DrawTextLayout(D2D1::Point2F(panel.left + px(16), y), layout.get(), brush_.get());
                y += metrics.height + px(10);
            }
        }
    }

    // Atajos de teclado.
    if (helpVisible_) {
        static const std::pair<const wchar_t*, const wchar_t*> rows[] = {
            {L"→  Espacio  AvPág", L"Siguiente"},          {L"←  Retroceso  RePág", L"Anterior"},
            {L"Inicio / Fin", L"Primera / última"},         {L"Rueda, + / −", L"Zoom"},
            {L"Arrastrar", L"Mover"},                       {L"Doble clic, 0 / 1", L"Ajustar / 100 %"},
            {L"R / Mayús+R", L"Girar (no modifica el archivo)"}, {L"F / F11, Esc", L"Pantalla completa"},
            {L"I", L"Información"},                         {L"Supr", L"Enviar a la papelera"},
            {L"Ctrl+O", L"Abrir"},                          {L"F1 / H", L"Esta ayuda"},
        };
        const float rowH = px(26);
        const float cardW = px(440), cardH = px(56) + rowH * float(std::size(rows));
        const D2D1_RECT_F card = D2D1::RectF((width_ - cardW) / 2, (height_ - cardH) / 2, (width_ + cardW) / 2, (height_ + cardH) / 2);
        fill(dc, card, px(10), kChrome, 0.95f);
        text(dc, L"Atajos de teclado", titleFormat_.get(), D2D1::RectF(card.left + px(20), card.top + px(10), card.right, card.top + px(40)),
             kText, 0.96f);
        float y = card.top + px(46);
        for (const auto& [keys, action] : rows) {
            text(dc, keys, smallFormat_.get(), D2D1::RectF(card.left + px(20), y, card.left + px(210), y + rowH), kAccent, 0.95f);
            text(dc, action, smallFormat_.get(), D2D1::RectF(card.left + px(215), y, card.right - px(16), y + rowH), kText, 0.9f);
            y += rowH;
        }
    }

    // Aviso emergente (p. ej. «enviado a la papelera»).
    if (toastUntil_ >= 0) {
        const float alpha = now <= toastUntil_ ? 1.0f : float(std::max(0.0, 1.0 - (now - toastUntil_) / 0.3));
        const float w = px(32) + float(toast_.size()) * px(7.0f);
        const float bottom = (a > 0.01f && !model.strip.empty() ? height_ - px(kStrip) : height_) - px(16);
        const D2D1_RECT_F pill = D2D1::RectF((width_ - w) / 2, bottom - px(36), (width_ + w) / 2, bottom);
        fill(dc, pill, px(18), 0x2B2B2B, 0.95f * alpha);
        text(dc, toast_, smallFormat_.get(), D2D1::RectF(pill.left + px(16), pill.top, pill.right - px(12), pill.bottom), kText, alpha);
    }
}
