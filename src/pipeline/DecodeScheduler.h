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

// Detail: una zona de una imagen vectorial a la escala exacta a la que se ve.
enum class DecodeKind { Preview, Full, Detail };

struct DecodeJob {
    std::wstring path;
    DecodeKind kind = DecodeKind::Full;
    int priority = 0;  // menor = más urgente
    // Preview: la pantalla en la que se muestra. La imagen se reduce hasta lo que aún basta para verla ajustada a
    // ella; si no se puede reducir, el resultado es la completa (DecodeOutput::kind).
    // Las vectoriales se dibujan siempre a ese tamaño, y son la completa.
    uint32_t minWidth = 0;
    uint32_t minHeight = 0;
    // Precarga de una vecina: si resulta ser gigante (teselada) se descarta sin reservar memoria;
    // se decodificará cuando se llegue a ella.
    bool prefetch = false;
    VectorRegion region{};  // Detail
};

struct DecodeOutput {
    std::wstring path;
    DecodeKind kind = DecodeKind::Full;  // una Preview sin reducción posible sale como Full
    ImageInfo info;                     // dimensiones originales
    std::vector<StagingFrame> frames;   // uno si es estática; en una Preview, más pequeño que info
    std::shared_ptr<TilePyramid> tiled;  // en lugar de frames, si es demasiado grande para una textura
    std::wstring error;
    bool skipped = false;  // Preview innecesaria: el formato no escala o la imagen ya cabe en pantalla
    bool hdrMode = false;  // decodificada para una pantalla HDR (setHdrOutput)
    bool dark = false;     // decodificada para el modo oscuro (setDark)
    VectorRegion region{};  // Detail: la zona que cubre su único fotograma
    bool keepsMoving = false;  // Detail: la animación sigue después de ese fotograma
    double ms = 0;
};

// El dispositivo GPU, que al arrancar todavía se está creando mientras empiezan las decodificaciones.
using GpuFuture = std::shared_future<const GpuDevice*>;

// Pool de hilos que decodifica directamente en texturas staging.
// La UI declara qué trabajos quiere en cada momento; lo demás se cancela.
// Mientras el dispositivo no existe (arranque) se decodifica en RAM y se copia a la staging al final.
class DecodeScheduler {
public:
    // `onResult` se llama desde un hilo de trabajo cuando hay resultados nuevos o cuando el último trabajo en
    // marcha se cancela (sin resultados: el planificador se ha quedado sin trabajo).
    DecodeScheduler(GpuFuture gpu, std::function<void()> onResult);
    ~DecodeScheduler();

    // Sustituye el conjunto de trabajos deseados. Los que no aparecen se cancelan
    // (en cola o en marcha); los que ya están en marcha o terminados no se repiten.
    // `keepRunning`: imágenes que no se piden ahora pero que, si ya se están decodificando, se dejan terminar.
    void setJobs(std::vector<DecodeJob> jobs, const std::vector<std::wstring>& keepRunning = {});
    std::vector<DecodeOutput> takeResults();
    // Hay resultados sin recoger.
    bool hasResults();
    // Nada en cola ni decodificándose.
    bool idle();
    // Pantalla HDR: las imágenes HDR se decodifican en float 16 sin tone-mapping (desde el próximo trabajo).
    void setHdrOutput(bool on) { hdrOutput_ = on; }
    // Modo oscuro: algunos SVG tienen otros colores para él (desde el próximo trabajo).
    void setDark(bool on) { dark_ = on; }

private:
    struct Running {
        std::wstring path;
        DecodeKind kind;
        bool prefetch;
        std::stop_source stop;
    };

    bool runnable(const DecodeJob& job) const;

    void workerLoop(std::stop_token stop);

    GpuFuture gpu_;
    std::function<void()> onResult_;
    std::atomic<bool> hdrOutput_ = false, dark_ = false;
    std::mutex mutex_;
    std::condition_variable_any wake_;
    std::vector<DecodeJob> queue_;
    std::list<Running> running_;
    std::vector<DecodeOutput> results_;
    std::vector<std::jthread> workers_;  // último: se unen antes de destruir lo demás
};
