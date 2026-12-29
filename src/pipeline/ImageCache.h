#pragma once

#include "render/GpuImage.h"

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Imágenes ya residentes en VRAM, por ruta. Las protegidas (la actual y sus vecinas) nunca se expulsan; las demás
// se descartan con releaseUnprotected(), en reposo, o antes por LRU si se pasa del presupuesto.
class ImageCache {
public:
    explicit ImageCache(uint64_t budgetBytes) : budget_(budgetBytes) {}

    std::shared_ptr<GpuImage> full(const std::wstring& path);
    std::shared_ptr<GpuImage> preview(const std::wstring& path);
    bool contains(const std::wstring& path) const { return entries_.contains(path); }
    // Una imagen completa sustituye a su vista previa.
    void put(const std::wstring& path, bool isPreview, std::shared_ptr<GpuImage> image);
    void setProtected(std::vector<std::wstring> paths);
    // Descarta todo lo que no esté protegido; devuelve los bytes liberados.
    uint64_t releaseUnprotected();
    // Se queda solo con estas rutas; el resto se descarta ya.
    void keepOnly(std::vector<std::wstring> paths);
    // El archivo cambió en disco: se descarta para volver a decodificarlo.
    void remove(const std::wstring& path);
    // Descarta las entradas con alguna imagen que cumpla `predicate` (p. ej. HDR al cambiar de pantalla).
    void removeIf(const std::function<bool(const GpuImage&)>& predicate);
    void clear();

    uint64_t budget() const { return budget_; }
    void setBudget(uint64_t bytes) {
        budget_ = bytes;
        evict();
    }
    uint64_t used() const { return used_; }

private:
    struct Entry {
        std::shared_ptr<GpuImage> full;
        std::shared_ptr<GpuImage> preview;
        uint64_t lastUse = 0;
        uint64_t bytes() const { return (full ? full->bytes() : 0) + (preview ? preview->bytes() : 0); }
    };

    Entry* find(const std::wstring& path);
    void evict();

    uint64_t budget_;
    uint64_t used_ = 0;
    uint64_t clock_ = 0;
    std::unordered_map<std::wstring, Entry> entries_;
    std::unordered_set<std::wstring> protected_;
};
