#include "decode/Parallel.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <exception>

namespace {

thread_local int undivided = 0;

struct Batch {
    const std::function<void(uint32_t)>& work;
    uint32_t count;
    std::atomic<uint32_t> next = 0;
    std::atomic<bool> failed = false;
    std::exception_ptr error;

    void run() noexcept {
        for (uint32_t k; !failed && (k = next++) < count;) {
            try {
                work(k);
            } catch (...) {
                if (!failed.exchange(true))
                    error = std::current_exception();
            }
        }
    }
};

}  // namespace

UndividedScope::UndividedScope() { ++undivided; }
UndividedScope::~UndividedScope() { --undivided; }

uint32_t AvailableProcessors() {
    if (undivided)
        return 1;
    // Con afinidad restringida cuenta la del proceso; si no, todos los del equipo, también con más de 64.
    DWORD_PTR process = 0, system = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &process, &system) && process && process != system)
        return uint32_t(std::popcount(process));
    return std::max(1u, uint32_t(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS)));
}

void ParallelFor(uint32_t count, const std::function<void(uint32_t)>& work) {
    Batch batch{work, count};
    const uint32_t helpers = count > 1 ? std::min(count, AvailableProcessors()) - 1 : 0;
    PTP_WORK pool = helpers ? CreateThreadpoolWork([](PTP_CALLBACK_INSTANCE, void* b, PTP_WORK) { static_cast<Batch*>(b)->run(); },
                                                   &batch, nullptr)
                            : nullptr;  // si falla, lo hace todo este hilo
    for (uint32_t i = 0; pool && i < helpers; ++i)
        SubmitThreadpoolWork(pool);
    batch.run();
    if (pool) {
        WaitForThreadpoolWorkCallbacks(pool, TRUE);  // los que no han llegado a empezar ya no hacen falta
        CloseThreadpoolWork(pool);
    }
    if (batch.error)
        std::rethrow_exception(batch.error);
}

void ParallelRows(uint32_t width, uint32_t height, const std::function<void(uint32_t, uint32_t)>& work) {
    constexpr uint64_t kBlockPixels = 128 * 1024;  // lo bastante para que repartirlo no cueste más que hacerlo
    const uint32_t rows = uint32_t(std::clamp<uint64_t>(kBlockPixels / std::max(width, 1u), 1, std::max(height, 1u)));
    ParallelFor(uint32_t((uint64_t(height) + rows - 1) / rows),
                [&](uint32_t k) { work(k * rows, std::min(height, (k + 1) * rows)); });
}
