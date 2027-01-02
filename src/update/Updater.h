#pragma once

#include <windows.h>

#include <memory>
#include <string>

// Actualizaciones desde las releases de GitHub. Una vez al mes (se puede desactivar) o a petición, se descarga un
// manifiesto pequeño de la última release: una línea con versión, tamaño y SHA-256 del instalador, y otra con su firma
// ECDSA P-256 (packaging/make-setup.ps1). Nada se ofrece ni se ejecuta sin comprobarla con la clave pública que lleva
// Visor dentro. El instalador solo se descarga cuando el usuario lo pide, y lo sustituye todo él: VisorSetup.exe /update.
//
// La red y la criptografía van en otro hilo; cada cambio llega a la ventana como un mensaje. Se usa desde un solo hilo.
class Updater {
public:
    enum class Phase {
        Idle,
        Checking,
        UpToDate,
        CheckFailed,
        Available,
        Downloading,
        Ready,  // descargado y comprobado: falta install()
        Installing,
        Failed,  // no se pudo descargar o ejecutar
    };
    struct Status {
        Phase phase = Phase::Idle;
        std::wstring version;  // la nueva
        int percent = 0;       // descargado
        bool manual = false;   // la consulta la pidió el usuario
    };

    ~Updater() { cancel(); }

    // Solo se actualiza la copia instalada con VisorSetup: ni el paquete MSIX (lo hace la Store) ni una compilación suelta.
    static bool Supported();
    static bool Automatic();
    static void SetAutomatic(bool enabled);
    static const wchar_t* DownloadPage();

    // Los avisos llegan a `hwnd` como `message`.
    void attach(HWND hwnd, UINT message) { hwnd_ = hwnd, message_ = message; }
    // Si toca (o si ya se sabía que hay una versión nueva), en segundo plano. Sin conexión, no dice nada.
    void checkIfDue();
    void checkNow();
    void download();
    // Ejecuta el instalador, que cerrará Visor y volverá a abrir `image` (vacía: sin imagen).
    void install(const std::wstring& image);
    // No volver a ofrecer esta versión (salvo que se busque a mano).
    void skip();
    // Abandona lo que esté en marcha y vuelve al reposo; con una descarga a medias, a ofrecerla.
    void cancel();

    Status status() const;

private:
    struct Operation;
    void start(Phase phase, bool manual);

    HWND hwnd_ = nullptr;
    UINT message_ = 0;
    std::shared_ptr<Operation> operation_;  // compartida con su hilo, que puede sobrevivir a la ventana
};
