#include "render/TilePyramid.h"

#include <algorithm>
#include <execution>
#include <numeric>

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
        auto& buffer = storage_.emplace_back(size_t(width) * height * 4);
        const Level dst{width, height, size_t(width) * 4, buffer.data()};

        // Promedio de 2×2 en premultiplicado (correcto con alfa); el borde impar repite la última fila/columna.
        std::vector<uint32_t> rows(height);
        std::iota(rows.begin(), rows.end(), 0u);
        std::for_each(std::execution::par, rows.begin(), rows.end(), [&](uint32_t y) {
            const uint8_t* a = src.pixels + size_t(2 * y) * src.pitch;
            const uint8_t* b = src.pixels + size_t(std::min(2 * y + 1, src.height - 1)) * src.pitch;
            uint8_t* out = buffer.data() + size_t(y) * dst.pitch;
            for (uint32_t x = 0; x < width; ++x) {
                const size_t x0 = size_t(2 * x) * 4;
                const size_t x1 = size_t(std::min(2 * x + 1, src.width - 1)) * 4;
                for (int c = 0; c < 4; ++c)
                    out[size_t(x) * 4 + c] = uint8_t((a[x0 + c] + a[x1 + c] + b[x0 + c] + b[x1 + c] + 2) >> 2);
            }
        });
        levels_.push_back({width, height, dst.pitch, buffer.data()});
        bytes_ += buffer.size();
    }
}
