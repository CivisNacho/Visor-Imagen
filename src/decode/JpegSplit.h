#pragma once

#include <cstdint>
#include <functional>
#include <span>
#include <stop_token>
#include <vector>

// Una franja de un JPEG secuencial, como JPEG aparte que libjpeg decodifica sin saber que es un trozo.
struct JpegStrip {
    std::vector<uint8_t> jpeg;
    uint32_t height;    // en píxeles, con las filas de más
    uint32_t firstRow;  // fila de MCU de la imagen que ocupa su primera fila
    uint32_t keepFirst, keepLast;  // filas de MCU que le tocan: [keepFirst, keepLast)
};

enum class SplitResult { Done, Unsuitable, Stopped };

// Reparte entre varios hilos un JPEG secuencial sin marcadores de reinicio, que es lo normal. Los datos Huffman no dicen
// dónde empieza cada fila, pero el código se resincroniza solo: cada trozo se empieza a leer en un punto cualquiera, y
// el anterior sigue hasta coincidir con él en el comienzo de una MCU; desde ahí lo leído en el segundo es correcto. Con las posiciones exactas, cada franja se monta como un JPEG y `decode` se llama en su hilo.
// `scan`: los datos tras la cabecera SOS (hasta el final del archivo). `header`: desde SOI hasta ahí.
// Unsuitable: el archivo no se presta (pequeño, dañado, truncado…) o falló una franja; decide la pasada única.
SplitResult SplitJpeg(std::span<const uint8_t> header, std::span<const uint8_t> scan,
                      const std::function<bool(const JpegStrip&)>& decode, const std::stop_token& stop);
