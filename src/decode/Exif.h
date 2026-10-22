#pragma once

#include <cstdint>
#include <span>

// Orientación EXIF (1–8) a partir de un bloque TIFF ("II*\0" o "MM\0*").
// Devuelve 1 (normal) si no hay etiqueta o los datos no son válidos.
uint8_t ExifOrientation(std::span<const uint8_t> tiff);

// Igual, pero acepta el prefijo "Exif\0\0" de los segmentos APP1 de JPEG y los chunks de WebP.
uint8_t ExifOrientationWithHeader(std::span<const uint8_t> data);
