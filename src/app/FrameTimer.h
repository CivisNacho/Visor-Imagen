#pragma once

#include <windows.h>
#include <wil/resource.h>
#include <wil/result.h>

#include <algorithm>
#include <chrono>

// Avisa a la ventana con un mensaje en un instante dado: marca el paso de las animaciones. SetTimer redondea al
// tic del sistema (15,6 ms): 20 ms se quedaban en 31-47. Aquí espera el núcleo, con un temporizador de alta
// resolución, y el grupo de subprocesos publica el mensaje: llega también dentro de los bucles modales de Windows.
class FrameTimer {
public:
    using Clock = std::chrono::steady_clock;

    FrameTimer(HWND hwnd, UINT message) : hwnd_(hwnd), message_(message) {
        timer_.reset(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS));
        if (!timer_)  // Windows 10 anterior a 1803
            timer_.reset(CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS));
        THROW_LAST_ERROR_IF(!timer_);
        wait_.reset(CreateThreadpoolWait(
            [](PTP_CALLBACK_INSTANCE, void* self, PTP_WAIT, TP_WAIT_RESULT) {
                const auto* timer = static_cast<const FrameTimer*>(self);
                PostMessageW(timer->hwnd_, timer->message_, 0, 0);
            },
            this, nullptr));
        THROW_LAST_ERROR_IF(!wait_);
    }
    FrameTimer(const FrameTimer&) = delete;
    FrameTimer& operator=(const FrameTimer&) = delete;

    // Sustituye al aviso anterior. Uno ya publicado puede llegar igualmente: quien lo recibe comprueba la hora.
    void start(Clock::time_point due) {
        using Ticks = std::chrono::duration<LONGLONG, std::ratio<1, 10'000'000>>;
        LARGE_INTEGER relative;
        relative.QuadPart = -std::max<LONGLONG>(1, std::chrono::ceil<Ticks>(due - Clock::now()).count());
        SetWaitableTimer(timer_.get(), &relative, 0, nullptr, nullptr, FALSE);
        SetThreadpoolWait(wait_.get(), timer_.get(), nullptr);
    }
    void stop() {
        SetThreadpoolWait(wait_.get(), nullptr, nullptr);
        CancelWaitableTimer(timer_.get());
    }

private:
    HWND hwnd_;
    UINT message_;
    wil::unique_handle timer_;
    wil::unique_threadpool_wait wait_;  // último: al destruirse espera a que acabe un aviso en curso
};
