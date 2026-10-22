#include "pipeline/DecodeScheduler.h"

#include "pipeline/MappedFile.h"

#include <wil/resource.h>

#include <algorithm>
#include <chrono>

namespace {

using Clock = std::chrono::steady_clock;

// Archivo → decodificador → textura staging mapeada. Se ejecuta en un hilo de trabajo.
DecodeOutput Run(const GpuDevice& gpu, const DecodeJob& job, const std::stop_token& stop) {
    DecodeOutput out;
    out.path = job.path;
    out.kind = job.kind;
    const auto start = Clock::now();
    try {
        MappedFile file;
        auto decoder = file.open(job.path) ? CreateDecoder(file.bytes()) : nullptr;
        if (!file.bytes().data()) {
            out.error = L"No se pudo abrir el archivo.";
        } else if (!decoder) {
            out.error = L"Formato no soportado todavía.";
        } else if (!SafeReadInfo(*decoder, out.info)) {
            out.error = L"El archivo está dañado o usa una variante no soportada.";
        } else {
            uint32_t denominator = 1;
            if (job.kind == DecodeKind::Preview) {
                // La escala más pequeña que todavía cubre el viewport.
                const uint32_t maxDenominator = decoder->maxScaleDenominator();
                while (denominator * 2 <= maxDenominator &&
                       ScaledSize(out.info.width, denominator * 2) >= job.minWidth &&
                       ScaledSize(out.info.height, denominator * 2) >= job.minHeight)
                    denominator *= 2;
                // En JPEG domina la decodificación entrópica, que no se abarata al escalar: a 1/2 la
                // vista previa cuesta casi lo mismo que la completa y solo le resta CPU. Compensa desde 1/4.
                out.skipped = denominator < 4;
            }
            const uint32_t width = ScaledSize(out.info.width, denominator);
            const uint32_t height = ScaledSize(out.info.height, denominator);
            if (out.skipped) {
            } else if (width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
                out.error = L"Imagen mayor de 16384 px: requiere teselado (fase 6).";
            } else {
                out.staging = gpu.createStaging(width, height);
                uint32_t pitch = 0;
                auto* data = static_cast<uint8_t*>(gpu.map(out.staging, pitch));
                bool ok = false;
                if (data) {
                    auto unmap = wil::scope_exit([&] { gpu.unmap(out.staging); });
                    ok = SafeDecode(*decoder, {data, pitch}, denominator, stop);
                }
                if (!ok) {
                    out.staging = {};
                    out.error = L"No se pudo decodificar la imagen.";
                }
            }
        }
    } catch (...) {
        out.staging = {};
        out.error = L"Error interno al cargar la imagen.";
    }
    out.ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    return out;
}

bool Same(const std::wstring& path, DecodeKind kind, const DecodeJob& job) {
    return job.kind == kind && job.path == path;
}

}  // namespace

DecodeScheduler::DecodeScheduler(const GpuDevice& gpu, std::function<void()> onResult)
    : gpu_(gpu), onResult_(std::move(onResult)) {
    // Deja núcleos libres para la UI y el driver; más hilos solo compiten por memoria.
    const unsigned count = std::clamp(std::thread::hardware_concurrency(), 4u, 10u) - 2;
    for (unsigned i = 0; i < count; ++i)
        workers_.emplace_back([this](std::stop_token stop) { workerLoop(stop); });
}

DecodeScheduler::~DecodeScheduler() {
    {
        std::lock_guard lock(mutex_);
        queue_.clear();
        for (auto& running : running_)
            running.stop.request_stop();
    }
    workers_.clear();
}

void DecodeScheduler::setJobs(std::vector<DecodeJob> jobs) {
    std::lock_guard lock(mutex_);
    for (auto& running : running_) {
        const bool wanted = std::ranges::any_of(jobs, [&](const DecodeJob& j) { return Same(running.path, running.kind, j); });
        if (!wanted)
            running.stop.request_stop();
    }
    std::erase_if(jobs, [&](const DecodeJob& job) {
        return std::ranges::any_of(running_, [&](const Running& r) {
                   return !r.stop.stop_requested() && Same(r.path, r.kind, job);
               }) ||
               std::ranges::any_of(results_, [&](const DecodeOutput& r) { return Same(r.path, r.kind, job); });
    });
    queue_ = std::move(jobs);
    wake_.notify_all();
}

std::vector<DecodeOutput> DecodeScheduler::takeResults() {
    std::lock_guard lock(mutex_);
    return std::exchange(results_, {});
}

void DecodeScheduler::workerLoop(std::stop_token stop) {
    std::unique_lock lock(mutex_);
    for (;;) {
        if (!wake_.wait(lock, stop, [&] { return !queue_.empty(); }))
            return;
        const auto best = std::ranges::min_element(queue_, {}, &DecodeJob::priority);
        const DecodeJob job = std::move(*best);
        queue_.erase(best);
        const auto running = running_.insert(running_.end(), Running{job.path, job.kind, {}});
        const std::stop_token jobStop = running->stop.get_token();

        lock.unlock();
        DecodeOutput out = Run(gpu_, job, jobStop);
        lock.lock();

        running_.erase(running);
        if (jobStop.stop_requested() || stop.stop_requested())
            continue;
        results_.push_back(std::move(out));
        lock.unlock();
        onResult_();
        lock.lock();
    }
}
