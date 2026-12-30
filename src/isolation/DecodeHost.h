#pragma once

#include "decode/Decoder.h"
#include "isolation/Protocol.h"

#include <windows.h>
#include <wil/resource.h>

#include <condition_variable>
#include <memory>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

// Un proceso VisorDecode.exe vivo y su canal (named pipe con E/S solapada).
class HostProcess {
public:
    // Lanza el hijo con token restringido de integridad baja, mitigaciones y dentro de `job`.
    static std::unique_ptr<HostProcess> Launch(HANDLE job);
    ~HostProcess();

    // Duplica un handle en el hijo (0 = misma acceso). Devuelve su valor allí, o 0 si falla.
    uint64_t share(HANDLE handle, DWORD access) const;
    // Petición y respuesta. Espera a la vez a la respuesta, a la muerte del hijo y a la cancelación, sin tope de
    // tiempo: nada distingue un hijo colgado de uno lento. Si se cuelga solo retiene a este hilo de trabajo, y se
    // termina en cuanto la imagen deja de hacer falta (al pasar a otra o cerrar). false si muere o se cancela: el
    // proceso queda terminado y no debe reutilizarse.
    bool call(const HostRequest& request, HostReply& reply, const std::stop_token& stop, std::span<const VectorRegion::Click> clicks = {});
    bool alive() const { return alive_; }

private:
    HostProcess() = default;
    bool transfer(void* data, DWORD size, bool write);
    // Decodifica para el hijo una imagen que hay dentro de la que lee (Protocol.h). false si se pierde el canal.
    bool lendImage(uint64_t bytes, const std::stop_token& stop);
    void kill();

    wil::unique_process_information info_;
    wil::unique_hfile pipe_;
    wil::unique_event event_{wil::EventOptions::ManualReset};   // E/S del pipe completada
    wil::unique_event cancel_{wil::EventOptions::ManualReset};  // la petición en curso ya no hace falta
    bool alive_ = true;
};

// Procesos aislados reutilizables (como mucho kMaxHosts a la vez), todos en un job object.
class HostPool {
public:
    static constexpr int kMaxHosts = 4;
    static HostPool& Instance();

    // Espera a que haya uno libre; nullptr si se cancela antes.
    std::unique_ptr<HostProcess> acquire(const std::stop_token& stop);
    // Devuelve un proceso sano al pool o, si murió, libera su plaza.
    void release(std::unique_ptr<HostProcess> host);
    // Lanza un proceso en segundo plano si no hay ninguno libre (carpeta con PSD/HEIC a la vista).
    void prewarm();
    // Termina los que no se están usando (el visor pasa a segundo plano).
    void releaseIdle();

private:
    HostPool();

    wil::unique_handle job_;
    std::mutex mutex_;
    std::condition_variable_any available_;
    std::vector<std::unique_ptr<HostProcess>> idle_;
    int live_ = 0;
    bool prewarming_ = false;
    std::jthread prewarmer_;  // último: se une antes de destruir lo demás
};

// IDecoder que delega en VisorDecode.exe: PSD/PSB (parser propio), HEIC (libheif), SVG (lunasvg) y los TIFF que WIC no abre.
class IsolatedDecoder final : public IDecoder {
public:
    // `scalable`: el formato (por su firma) admite vista previa reducida, para descartarla sin
    // lanzar un proceso. Tras readInfo manda lo que diga el proceso aislado. `stop` cancela readInfo.
    IsolatedDecoder(HANDLE file, bool scalable, std::stop_token stop, bool dark = false)
        : file_(file), stop_(std::move(stop)), maxDenominator_(scalable ? 8 : 1), dark_(dark) {}
    ~IsolatedDecoder() override;

    bool readInfo(ImageInfo& info) override;
    uint32_t maxScaleDenominator() const override { return maxDenominator_; }
    bool decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) override;
    bool decodeRegion(const DecodeTarget& target, const VectorRegion& region, const std::stop_token& stop) override;
    bool keepsMoving() const override { return moves_; }
    bool supportsHdrOutput() const override { return hdrOutput_; }

private:
    // Envía `request` con la memoria de salida y deja en `target` los width×height píxeles que devuelve el hijo.
    bool transfer(HostRequest request, const DecodeTarget& target, uint32_t width, uint32_t height, const std::stop_token& stop,
                  std::span<const VectorRegion::Click> clicks = {});

    HANDLE file_;
    std::stop_token stop_;
    std::unique_ptr<HostProcess> host_;
    uint32_t maxDenominator_;
    uint32_t width_ = 0, height_ = 0;
    bool dark_ = false;
    bool hdrOutput_ = false;
    bool moves_ = false;
};
