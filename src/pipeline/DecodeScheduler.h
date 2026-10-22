#pragma once

#include "decode/Decoder.h"
#include "render/GpuDevice.h"
#include "render/GpuImage.h"
#include "render/TilePyramid.h"

#include <atomic>
#include <condition_variable>
#include <future>
#include <functional>
#include <list>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Thumbnail: miniatura de ≤ 256 px para la tira (decodificación reducida si el formato lo permite).
enum class DecodeKind { Preview, Full, Thumbnail };

struct DecodeJob {
    std::wstring path;
    DecodeKind kind = DecodeKind::Full;
    int priority = 0;  // menor = más urgente
    // Preview: tamaño mínimo que debe cubrir (el viewport).
    uint32_t minWidth = 0;
    uint32_t minHeight = 0;
    // Precarga de una vecina: si resulta ser gigante (teselada) se descarta sin reservar memoria;
    // se decodificará cuando se llegue a ella.
    bool prefetch = false;
};

struct DecodeOutput {
    std::wstring path;
    DecodeKind kind = DecodeKind::Full;
    ImageInfo info;                     // dimensiones originales
    std::vector<StagingFrame> frames;   // uno si es estática; en una Preview, más pequeño que info
    std::shared_ptr<TilePyramid> tiled;  // en lugar de frames, si es demasiado grande para una textura
    std::wstring error;
    bool skipped = false;  // Preview innecesaria: el formato no escala o la imagen ya cabe en pantalla
    bool hdrMode = false;  // decodificada para una pantalla HDR (setHdrOutput)
    double ms = 0;
};

// El dispositivo GPU, que al arrancar todavía se está creando mientras empiezan las decodificaciones.
using GpuFuture = std::shared_future<const GpuDevice*>;

// Pool de hilos que decodifica directamente en texturas staging.
// La UI declara qué trabajos quiere en cada momento; lo demás se cancela.
// Mientras el dispositivo no existe (arranque) se decodifica en RAM y se copia a la staging al final.
class DecodeScheduler {
public:
    // `onResult` se llama desde un hilo de trabajo cuando hay resultados nuevos.
    DecodeScheduler(GpuFuture gpu, std::function<void()> onResult);
    ~DecodeScheduler();

    // Sustituye el conjunto de trabajos deseados. Los que no aparecen se cancelan
    // (en cola o en marcha); los que ya están en marcha o terminados no se repiten.
    void setJobs(std::vector<DecodeJob> jobs);
    std::vector<DecodeOutput> takeResults();
    // Pantalla HDR: las imágenes HDR se decodifican en float 16 sin tone-mapping (desde el próximo trabajo).
    void setHdrOutput(bool on) { hdrOutput_ = on; }

private:
    struct Running {
        std::wstring path;
        DecodeKind kind;
        std::stop_source stop;
    };

    void workerLoop(std::stop_token stop);

    GpuFuture gpu_;
    std::function<void()> onResult_;
    std::atomic<bool> hdrOutput_ = false;
    std::mutex mutex_;
    std::condition_variable_any wake_;
    std::vector<DecodeJob> queue_;
    std::list<Running> running_;
    std::vector<DecodeOutput> results_;
    std::vector<std::jthread> workers_;  // último: se unen antes de destruir lo demás
};
