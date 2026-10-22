#pragma once

#include <windows.h>

#include <cstdint>
#include <vector>

// Lo que hace falta saber de la pantalla donde está la ventana para presentar el color.
struct DisplayInfo {
    HMONITOR monitor = nullptr;
    bool hdr = false;            // HDR activado en Windows: salida scRGB en float 16
    // Windows ya gestiona el color de la salida (HDR, o gestión automática del color en SDR):
    // no se aplica el perfil ICC por nuestra cuenta.
    bool osManaged = false;
    float sdrWhiteNits = 80;     // brillo del contenido SDR (control de Windows); solo cuenta en HDR
    float maxNits = 1000;        // pico de la pantalla
    std::vector<uint8_t> icc;    // perfil ICC de la pantalla en SDR; vacío si no hay o no hace falta

    bool operator==(const DisplayInfo&) const = default;
};

DisplayInfo QueryDisplay(HMONITOR monitor);
