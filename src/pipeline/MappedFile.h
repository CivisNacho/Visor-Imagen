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
    // Toma posesión de un handle ya abierto (el proceso aislado lo recibe duplicado).
    bool open(HANDLE file);
    void close();
    std::span<const uint8_t> bytes() const { return {view_, size_}; }
    HANDLE handle() const { return file_.get(); }

private:
    bool map();

    wil::unique_hfile file_;
    wil::unique_handle mapping_;
    const uint8_t* view_ = nullptr;
    size_t size_ = 0;
};
