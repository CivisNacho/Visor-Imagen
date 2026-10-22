#pragma once

#include <windows.h>

#include <string>
#include <thread>
#include <vector>

// Imágenes de una carpeta en orden natural (como el Explorador), con la posición actual.
// Vigila la carpeta y avisa a la ventana con `message` cuando cambian sus archivos.
class FolderModel {
public:
    void open(const std::wstring& filePath, HWND notify, UINT message);
    // Vuelve a listar conservando el archivo actual; si se borró, se queda en la misma posición.
    void rescan();

    bool empty() const { return files_.empty(); }
    size_t size() const { return files_.size(); }
    size_t index() const { return index_; }
    const std::wstring& at(size_t i) const { return files_[i]; }
    const std::wstring& current() const { return files_[index_]; }
    void moveTo(size_t index) { index_ = index; }

private:
    void scan(const std::wstring& keep);

    std::wstring directory_;
    std::vector<std::wstring> files_;  // rutas completas
    size_t index_ = 0;
    std::jthread watcher_;
};
