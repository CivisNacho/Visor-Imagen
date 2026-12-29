#include "render/TilePyramid.h"

#include <algorithm>
#include <execution>
#include <numeric>

#if defined(_M_X64) || defined(_M_IX86)
#include <emmintrin.h>
#endif

namespace {

// Una fila reducida a la mitad: promedio redondeado de cada bloque de 2×2, canal a canal. De 4 en 4 píxeles con
// SSE2, con el mismo resultado que el bucle escalar (que hace el resto y el borde impar). En ARM64, solo el escalar.
void HalveRow(const uint8_t* a, const uint8_t* b, uint32_t srcWidth, uint8_t* out, uint32_t width) {
    uint32_t x = 0;
#if defined(_M_X64) || defined(_M_IX86)
    const __m128i zero = _mm_setzero_si128(), two = _mm_set1_epi16(2);
    // Dos píxeles de salida (16 bits por canal) a partir de cuatro de cada fila.
    const auto halve = [&](const uint8_t* p, const uint8_t* q) {
        const __m128i u = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q));
        const __m128i lo = _mm_add_epi16(_mm_unpacklo_epi8(u, zero), _mm_unpacklo_epi8(v, zero));
        const __m128i hi = _mm_add_epi16(_mm_unpackhi_epi8(u, zero), _mm_unpackhi_epi8(v, zero));
        const __m128i sum = _mm_add_epi16(_mm_unpacklo_epi64(lo, hi), _mm_unpackhi_epi64(lo, hi));
        return _mm_srli_epi16(_mm_add_epi16(sum, two), 2);
    };
    for (; 2 * uint64_t(x) + 8 <= srcWidth; x += 4) {
        const size_t at = size_t(x) * 8;
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + size_t(x) * 4),
                         _mm_packus_epi16(halve(a + at, b + at), halve(a + at + 16, b + at + 16)));
    }
#endif
    for (; x < width; ++x) {
        const size_t x0 = size_t(2 * x) * 4;
        const size_t x1 = size_t(std::min(2 * x + 1, srcWidth - 1)) * 4;
        for (int c = 0; c < 4; ++c)
            out[size_t(x) * 4 + c] = uint8_t((a[x0 + c] + a[x1 + c] + b[x0 + c] + b[x1 + c] + 2) >> 2);
    }
}

}  // namespace

std::unique_ptr<TilePyramid> TilePyramid::Allocate(uint32_t width, uint32_t height) {
    const uint64_t bytes = uint64_t(width) * height * 4;
    std::unique_ptr<TilePyramid> pyramid(new TilePyramid());
    // La sección compromete toda la memoria al crearse: si no hay, falla aquí y no a mitad de decodificar.
    pyramid->section_.reset(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, DWORD(bytes >> 32),
                                               DWORD(bytes), nullptr));
    if (!pyramid->section_)
        return nullptr;
    pyramid->view_ = static_cast<uint8_t*>(MapViewOfFile(pyramid->section_.get(), FILE_MAP_ALL_ACCESS, 0, 0, 0));
    if (!pyramid->view_)
        return nullptr;
    pyramid->levels_.push_back({width, height, size_t(width) * 4, pyramid->view_});
    pyramid->bytes_ = bytes;
    return pyramid;
}

TilePyramid::~TilePyramid() {
    if (view_)
        UnmapViewOfFile(view_);
}

void TilePyramid::buildLevels() {
    while (std::max(levels_.back().width, levels_.back().height) > kOverviewSize) {
        const Level src = levels_.back();
        const uint32_t width = (src.width + 1) / 2, height = (src.height + 1) / 2;
        const size_t size = size_t(width) * height * 4;
        // Sin inicializar: ponerla a cero tocaría toda la memoria en un solo hilo antes de escribirla en paralelo.
        uint8_t* buffer = storage_.emplace_back(std::make_unique_for_overwrite<uint8_t[]>(size)).get();
        const Level dst{width, height, size_t(width) * 4, buffer};

        // Promedio de 2×2 en premultiplicado (correcto con alfa); el borde impar repite la última fila/columna.
        std::vector<uint32_t> rows(height);
        std::iota(rows.begin(), rows.end(), 0u);
        std::for_each(std::execution::par, rows.begin(), rows.end(), [&](uint32_t y) {
            const uint8_t* a = src.pixels + size_t(2 * y) * src.pitch;
            const uint8_t* b = src.pixels + size_t(std::min(2 * y + 1, src.height - 1)) * src.pitch;
            HalveRow(a, b, src.width, buffer + size_t(y) * dst.pitch, width);
        });
        levels_.push_back(dst);
        bytes_ += size;
    }
}
