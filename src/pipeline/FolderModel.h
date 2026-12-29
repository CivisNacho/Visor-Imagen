#pragma once

#include <windows.h>

#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// Imágenes de una carpeta en orden natural (como el Explorador), con la posición actual.
// Un hilo lista la carpeta, la vigila y la vuelve a listar cuando cambia; con cada lista avisa a la ventana con
// `message`, y esta la recoge con update(). Leer y ordenar miles de nombres nunca detiene la interfaz.
class FolderModel {
public:
    // Vuelve enseguida, con solo el archivo abierto (o vacío si no existe): la carpeta llega con el primer aviso.
    void open(const std::wstring& filePath, HWND notify, UINT message);
    // Deja de vigilar la carpeta (que se puede borrar o expulsar su unidad) y olvida la lista.
    void close();
    // Recoge la última lista, si hay una nueva, conservando el archivo actual; si se borró, se queda en la misma
    // posición.
    bool update();
    // El archivo actual ya no existe: la siguiente ocupa su lugar sin esperar al aviso.
    void removeCurrent();

    bool listed() const { return listed_; }  // la carpeta ya se conoce entera
    // Hay formatos que se decodifican en el proceso aislado.
    bool hasIsolated() const { return hasIsolated_; }
    bool empty() const { return files_.empty(); }
    size_t size() const { return files_.size(); }
    size_t index() const { return index_; }
    const std::wstring& at(size_t i) const { return files_[i]; }
    const std::wstring& current() const { return files_[index_]; }
    void moveTo(size_t index) { index_ = index; }

private:
    struct Listing {
        std::vector<std::wstring> files;  // rutas completas
        bool hasIsolated = false;
    };
    void watch(const std::stop_token& stop, const std::wstring& directory, const std::wstring& opened, HWND notify,
               UINT message);

    std::vector<std::wstring> files_;
    size_t index_ = 0;
    bool listed_ = false;
    bool hasIsolated_ = false;

    std::mutex mutex_;
    std::optional<Listing> latest_;  // última lista sin recoger
    std::jthread watcher_;           // último: se une antes de destruir lo demás
};
