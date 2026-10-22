#pragma once

#include <wil/resource.h>

#include <cstdint>
#include <span>
#include <string>

// Archivo proyectado en memoria de solo lectura.
class MappedFile {
public:
    MappedFile() = default;
    ~MappedFile();
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

    bool open(const std::wstring& path);
    std::span<const uint8_t> bytes() const { return {view_, size_}; }

private:
    wil::unique_hfile file_;
    wil::unique_handle mapping_;
    const uint8_t* view_ = nullptr;
    size_t size_ = 0;
};
