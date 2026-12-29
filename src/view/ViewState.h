#pragma once

#include <d2d1.h>

#include <cstdint>

// Zoom, paneo y rotación de la vista. La rotación nunca modifica la imagen ni el archivo.
class ViewState {
public:
    // Tamaño almacenado y orientación EXIF (1–8), que se aplica antes de la rotación del usuario.
    // `vector`: se puede ampliar sin perder nitidez, así que al ajustar llena la vista aunque sea pequeña.
    void setImage(uint32_t width, uint32_t height, uint8_t orientation = 1, bool vector = false);
    void setViewport(float width, float height);

    void fit();
    void actualSize();
    void toggleFitActual();
    void zoomAt(float factor, D2D1_POINT_2F screenPoint);
    void zoomCentered(float factor) { zoomAt(factor, {vw_ / 2, vh_ / 2}); }
    void pan(float dx, float dy);
    void rotate(int quarterTurns);
    // Zoom absoluto centrado, sin animación (pruebas con --dump --zoom).
    void setZoomImmediately(float zoom);

    // Avanza la animación suave hacia el zoom/paneo de destino; devuelve true mientras siga en movimiento.
    bool animate(float dtSeconds);
    bool animating() const {
        return dispZoom_ != zoom_ || dispPan_.x != pan_.x || dispPan_.y != pan_.y || dispAngle_ != angle_;
    }

    float zoom() const { return dispZoom_; }
    float targetZoom() const { return zoom_; }
    float minZoom() const;  // rango del control deslizante: del mínimo (o del ajuste, si es menor) a 6400 %
    static float MaxZoom();
    // Imagen (píxeles de origen) → pantalla (píxeles físicos).
    D2D1_MATRIX_3X2_F transform() const;
    // La misma al terminar la animación en curso.
    D2D1_MATRIX_3X2_F targetTransform() const;
    D2D1_SIZE_F viewport() const { return {vw_, vh_}; }

    float rotatedWidth() const { return quarter_ & 1 ? ih_ : iw_; }
    float rotatedHeight() const { return quarter_ & 1 ? iw_ : ih_; }

private:
    float fitZoom() const;
    void clampPan();
    D2D1_MATRIX_3X2_F compose(float zoom, D2D1_POINT_2F pan, bool turning) const;
    void snap() {
        dispZoom_ = zoom_;
        dispPan_ = pan_;
        angle_ = dispAngle_ = 90.0f * float(quarter_);  // normalizado: el ángulo no crece sin límite
    }

    float rawWidth_ = 0, rawHeight_ = 0;  // tal como está almacenada
    uint8_t orientation_ = 1;
    float iw_ = 0, ih_ = 0;               // ya orientada
    float vw_ = 0, vh_ = 0;
    float zoom_ = 1.0f;    // destino
    D2D1_POINT_2F pan_{};  // destino: desplazamiento del centro de la imagen respecto al centro de la vista
    float dispZoom_ = 1.0f;  // lo que se dibuja (converge al destino)
    D2D1_POINT_2F dispPan_{};
    int quarter_ = 0;      // giros de 90° en sentido horario
    float angle_ = 0;      // destino del giro en grados (continuo, con signo)
    float dispAngle_ = 0;  // el que se dibuja
    bool fitMode_ = true;
    bool vector_ = false;
};
