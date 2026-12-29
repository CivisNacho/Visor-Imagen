#pragma once

#include <wil/resource.h>

#include <cstdint>
#include <memory>
#include <vector>

// Imagen mayor que una textura (o que conviene no subir entera) en RAM: BGRA8 premultiplicado con su
// pirámide de reducciones 2×2. La GPU solo recibe la vista general (el último nivel) y los tiles visibles.
class TilePyramid {
public:
    struct Level {
        uint32_t width, height;
        size_t pitch;
        const uint8_t* pixels;
    };

    static constexpr uint32_t kOverviewSize = 2048;  // lado máximo del último nivel (vista general)

    // Reserva el nivel 0 en una sección respaldada por el archivo de paginación: el SO puede
    // paginarla y el proceso aislado puede escribir en ella directamente. nullptr si no hay memoria.
    static std::unique_ptr<TilePyramid> Allocate(uint32_t width, uint32_t height);
    ~TilePyramid();
    TilePyramid(const TilePyramid&) = delete;
    TilePyramid& operator=(const TilePyramid&) = delete;

    HANDLE section() const { return section_.get(); }
    uint8_t* base() const { return view_; }
    size_t pitch() const { return levels_[0].pitch; }

    // Genera los niveles reducidos (multihilo) hasta que el lado mayor cabe en kOverviewSize.
    void buildLevels();
    const std::vector<Level>& levels() const { return levels_; }
    uint64_t bytes() const { return bytes_; }

private:
    TilePyramid() = default;

    wil::unique_handle section_;
    uint8_t* view_ = nullptr;
    std::vector<std::unique_ptr<uint8_t[]>> storage_;  // niveles 1..n
    std::vector<Level> levels_;
    uint64_t bytes_ = 0;
};
