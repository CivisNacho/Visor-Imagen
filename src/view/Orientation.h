#pragma once

#include <d2d1helper.h>

#include <cstdint>

// Orientación EXIF (1–8) como matriz exacta (x' = x·m11 + y·m21, y' = x·m12 + y·m22) alrededor del origen:
// 2 espejo H, 3 180°, 4 espejo V, 5 transpuesta, 6 90° horario, 7 transversa, 8 90° antihorario.
inline D2D1::Matrix3x2F OrientationMatrix(uint8_t orientation) {
    static const float table[9][4] = {
        {1, 0, 0, 1}, {1, 0, 0, 1},  {-1, 0, 0, 1}, {-1, 0, 0, -1}, {1, 0, 0, -1},
        {0, 1, 1, 0}, {0, 1, -1, 0}, {0, -1, -1, 0}, {0, -1, 1, 0},
    };
    const float* o = table[orientation >= 1 && orientation <= 8 ? orientation : 1];
    return D2D1::Matrix3x2F(o[0], o[1], o[2], o[3], 0, 0);
}
