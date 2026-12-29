#include "view/ViewState.h"

#include "view/Orientation.h"

#include <algorithm>
#include <cmath>

namespace {
constexpr float kMinZoom = 0.01f;
constexpr float kMaxZoom = 64.0f;
}  // namespace

void ViewState::setImage(uint32_t width, uint32_t height, uint8_t orientation, bool vector) {
    vector_ = vector;
    rawWidth_ = float(width);
    rawHeight_ = float(height);
    orientation_ = orientation >= 1 && orientation <= 8 ? orientation : 1;
    // Las orientaciones 5–8 incluyen un giro de 90°: intercambian ancho y alto.
    const bool swap = orientation_ >= 5;
    iw_ = swap ? rawHeight_ : rawWidth_;
    ih_ = swap ? rawWidth_ : rawHeight_;
    quarter_ = 0;
    angle_ = 0;
    fit();
    snap();
}

void ViewState::setViewport(float width, float height) {
    vw_ = width;
    vh_ = height;
    if (fitMode_)
        fit();
    else
        clampPan();
    snap();
}

bool ViewState::animate(float dt) {
    if (!animating())
        return false;
    // Suavizado exponencial independiente de la tasa de fotogramas; el zoom en escala logarítmica.
    const float k = 1.0f - std::exp(-std::clamp(dt, 0.0f, 0.1f) * 16.0f);
    dispZoom_ *= std::pow(zoom_ / dispZoom_, k);
    dispPan_.x += (pan_.x - dispPan_.x) * k;
    dispPan_.y += (pan_.y - dispPan_.y) * k;
    dispAngle_ += (angle_ - dispAngle_) * k;
    if (std::fabs(std::log(zoom_ / dispZoom_)) < 0.0005f && std::fabs(pan_.x - dispPan_.x) < 0.05f &&
        std::fabs(pan_.y - dispPan_.y) < 0.05f && std::fabs(angle_ - dispAngle_) < 0.05f)
        snap();  // llega exacto: el 100 % queda nítido
    return animating();
}

float ViewState::fitZoom() const {
    if (iw_ <= 0 || ih_ <= 0 || vw_ <= 0 || vh_ <= 0)
        return 1.0f;
    // Las imágenes pequeñas no se amplían al ajustar, salvo las vectoriales.
    return std::min(vector_ ? kMaxZoom : 1.0f, std::min(vw_ / rotatedWidth(), vh_ / rotatedHeight()));
}

void ViewState::fit() {
    zoom_ = fitZoom();
    pan_ = {};
    fitMode_ = true;
}

void ViewState::actualSize() {
    zoom_ = 1.0f;
    pan_ = {};
    fitMode_ = false;
    clampPan();
}

void ViewState::toggleFitActual() {
    if (fitMode_ && zoom_ != 1.0f)
        actualSize();
    else
        fit();
}

float ViewState::minZoom() const {
    return std::min(kMinZoom, fitZoom());
}

float ViewState::MaxZoom() {
    return kMaxZoom;
}

void ViewState::zoomAt(float factor, D2D1_POINT_2F p) {
    const float newZoom = std::clamp(zoom_ * factor, std::min(kMinZoom, fitZoom()), kMaxZoom);
    // Mantiene fijo el punto de la imagen que está bajo el cursor.
    const float k = newZoom / zoom_;
    const float cx = vw_ / 2 + pan_.x;
    const float cy = vh_ / 2 + pan_.y;
    pan_.x = p.x - vw_ / 2 - (p.x - cx) * k;
    pan_.y = p.y - vh_ / 2 - (p.y - cy) * k;
    zoom_ = newZoom;
    fitMode_ = false;
    clampPan();
}

void ViewState::setZoomImmediately(float zoom) {
    zoom_ = std::clamp(zoom, kMinZoom, kMaxZoom);
    pan_ = {};
    fitMode_ = false;
    clampPan();
    snap();
}

void ViewState::pan(float dx, float dy) {
    // Arrastrar sigue al cursor sin retardo: mueve destino y vista a la vez.
    pan_.x += dx;
    pan_.y += dy;
    dispPan_.x += dx;
    dispPan_.y += dy;
    clampPan();
    const float mx = std::max(0.0f, (rotatedWidth() * dispZoom_ - vw_) / 2);
    const float my = std::max(0.0f, (rotatedHeight() * dispZoom_ - vh_) / 2);
    dispPan_.x = std::clamp(dispPan_.x, -mx, mx);
    dispPan_.y = std::clamp(dispPan_.y, -my, my);
}

void ViewState::rotate(int quarterTurns) {
    const int turns = ((quarterTurns % 4) + 4) % 4;
    quarter_ = (quarter_ + turns) & 3;
    angle_ += 90.0f * float(quarterTurns);  // con signo: la animación gira en el sentido pedido
    if (fitMode_) {
        fit();  // zoom y ángulo se animan juntos
        return;
    }
    // El paneo gira con la imagen alrededor del centro de la vista.
    for (int i = 0; i < turns; ++i)
        pan_ = {-pan_.y, pan_.x};
    clampPan();
}

void ViewState::clampPan() {
    const float mx = std::max(0.0f, (rotatedWidth() * zoom_ - vw_) / 2);
    const float my = std::max(0.0f, (rotatedHeight() * zoom_ - vh_) / 2);
    pan_.x = std::clamp(pan_.x, -mx, mx);
    pan_.y = std::clamp(pan_.y, -my, my);
}

D2D1_MATRIX_3X2_F ViewState::transform() const {
    return compose(dispZoom_, dispPan_, dispAngle_ != angle_);
}

D2D1_MATRIX_3X2_F ViewState::targetTransform() const {
    return compose(zoom_, pan_, false);
}

D2D1_MATRIX_3X2_F ViewState::compose(float zoom, D2D1_POINT_2F pan, bool turning) const {
    using M = D2D1::Matrix3x2F;
    // Rotación exacta (sin el error de sin/cos) para que D2D siga en el camino alineado a ejes.
    // Mientras se anima un giro, rotación general; al llegar, la exacta.
    static const float cosTable[4] = {1, 0, -1, 0};
    static const float sinTable[4] = {0, 1, 0, -1};
    const M rotation = turning
                           ? M::Rotation(dispAngle_)
                           : M(cosTable[quarter_], sinTable[quarter_], -sinTable[quarter_], cosTable[quarter_], 0, 0);

    const M orient = OrientationMatrix(orientation_);

    M m = M::Translation(-rawWidth_ / 2, -rawHeight_ / 2) * orient * rotation * M::Scale(zoom, zoom) *
          M::Translation(vw_ / 2 + pan.x, vh_ / 2 + pan.y);

    // Alinea la esquina superior izquierda a píxel entero: nitidez perfecta al 100 %.
    const D2D1_POINT_2F corners[] = {{0, 0}, {rawWidth_, 0}, {0, rawHeight_}, {rawWidth_, rawHeight_}};
    float minX = INFINITY, minY = INFINITY;
    for (const auto& c : corners) {
        const auto p = m.TransformPoint(c);
        minX = std::min(minX, p.x);
        minY = std::min(minY, p.y);
    }
    m._31 += std::round(minX) - minX;
    m._32 += std::round(minY) - minY;
    return m;
}
