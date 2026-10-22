#pragma once

#include "decode/Decoder.h"
#include "isolation/Protocol.h"

#include <windows.h>
#include <wil/resource.h>

#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

// Un proceso VisorDecode.exe vivo y su canal (named pipe con E/S solapada).
class HostProcess {
public:
    // Lanza el hijo con token restringido de integridad baja, mitigaciones y dentro de `job`.
    static std::unique_ptr<HostProcess> Launch(HANDLE job);
    ~HostProcess();

    // Duplica un handle en el hijo (0 = misma acceso). Devuelve su valor allí, o 0 si falla.
    uint64_t share(HANDLE handle, DWORD access) const;
    // Petición y respuesta. false si el hijo muere, no responde a tiempo o se cancela:
    // en ese caso el proceso queda terminado y no debe reutilizarse.
    bool call(const HostRequest& request, HostReply& reply, DWORD timeoutMs, const std::stop_token* stop);
    bool alive() const { return alive_; }

private:
    HostProcess() = default;
    bool transfer(void* data, DWORD size, bool write, ULONGLONG deadline, const std::stop_token* stop);
    void kill();

    wil::unique_process_information info_;
    wil::unique_hfile pipe_;
    wil::unique_event event_{wil::EventOptions::ManualReset};
    bool alive_ = true;
};

// Procesos aislados reutilizables (como mucho kMaxHosts a la vez), todos en un job object.
class HostPool {
public:
    static constexpr int kMaxHosts = 4;
    static HostPool& Instance();

    std::unique_ptr<HostProcess> acquire();
    // Devuelve un proceso sano al pool o, si murió, libera su plaza.
    void release(std::unique_ptr<HostProcess> host);
    // Lanza un proceso en segundo plano si no hay ninguno libre (carpeta con PSD/HEIC a la vista).
    void prewarm();

private:
    HostPool();

    wil::unique_handle job_;
    std::mutex mutex_;
    std::condition_variable available_;
    std::vector<std::unique_ptr<HostProcess>> idle_;
    int live_ = 0;
    bool prewarming_ = false;
    std::jthread prewarmer_;  // último: se une antes de destruir lo demás
};

// IDecoder que delega en VisorDecode.exe: PSD/PSB (parser propio) y HEIC (libheif).
class IsolatedDecoder final : public IDecoder {
public:
    // `scalable`: el formato (por su firma) admite vista previa reducida, para descartarla sin
    // lanzar un proceso. Tras readInfo manda lo que diga el proceso aislado.
    IsolatedDecoder(HANDLE file, bool scalable) : file_(file), maxDenominator_(scalable ? 8 : 1) {}
    ~IsolatedDecoder() override;

    bool readInfo(ImageInfo& info) override;
    uint32_t maxScaleDenominator() const override { return maxDenominator_; }
    bool decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) override;
    bool supportsHdrOutput() const override { return hdrOutput_; }

private:
    HANDLE file_;
    std::unique_ptr<HostProcess> host_;
    uint32_t maxDenominator_;
    uint32_t width_ = 0, height_ = 0;
    bool hdrOutput_ = false;
};
