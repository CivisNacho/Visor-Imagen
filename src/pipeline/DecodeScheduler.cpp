#include "pipeline/DecodeScheduler.h"

#include "app/Trace.h"
#include "decode/Parallel.h"
#include "i18n/Strings.h"
#include "pipeline/MappedFile.h"
#include "view/ViewState.h"

#include <wil/com.h>
#include <wil/resource.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <optional>
#include <stdexcept>

namespace {

using Clock = std::chrono::steady_clock;

// Límite de memoria de una animación: el resto de fotogramas se descarta y se repiten los primeros.
constexpr uint64_t kMaxAnimationBytes = 256ull << 20;

// Desde aquí (o con un lado mayor que el límite de textura) la imagen se tesela: una textura de
// 100 MP ya son 400 MB de VRAM más sus mips, y no cabe en el presupuesto de una GPU integrada.
constexpr uint64_t kTiledFromPixels = 100'000'000;
constexpr uint64_t kMaxTiledPixels = 1ull << 30;  // 4 GB en RAM

bool Ready(const GpuFuture& gpu) {
    return gpu.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

// Texturas staging de un fotograma (BGRA8 o planos YUV), mapeadas mientras vive el objeto.
// Si el dispositivo aún no existe (arranque), los planos van primero a RAM y take() los copia.
class FrameWriter {
public:
    FrameWriter(const GpuFuture& gpu, uint32_t width, uint32_t height, const std::optional<YuvLayout>& yuv,
                PixelFormat format = PixelFormat::Bgra8)
        : gpu_(gpu) {
        frame_.width = width;
        frame_.height = height;
        frame_.yuv = yuv;
        target_.format = format;
        if (!yuv) {
            sizes_[0] = {width, height, DxgiFormat(format), BytesPerPixel(format)};
        } else {
            const DXGI_FORMAT plane = yuv->sixteenBit ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
            for (int i = 0; i < 4; ++i)
                sizes_[i] = {yuv->planeWidth[i], yuv->planeHeight[i], plane, yuv->sixteenBit ? 2u : 1u};
        }
        uint8_t** pointers[4] = {&target_.data, &target_.planes[0], &target_.planes[1], &target_.planes[2]};
        uint32_t* pitches[4] = {&target_.pitch, &target_.planePitch[0], &target_.planePitch[1], &target_.planePitch[2]};
        if (!Ready(gpu)) {
            for (int i = 0; i < 4; ++i) {
                if (!sizes_[i].width)
                    continue;
                *pitches[i] = sizes_[i].width * sizes_[i].bytesPerPixel;
                // Sin inicializar: el decodificador escribe cada byte.
                memory_[i].reset(new uint8_t[size_t(*pitches[i]) * sizes_[i].height]);
                *pointers[i] = memory_[i].get();
            }
            return;
        }
        createStaging(*gpu.get());
        for (size_t i = 0; i < frame_.planes.size(); ++i) {
            if (!frame_.planes[i].texture)
                continue;
            *pointers[i] = static_cast<uint8_t*>(gpu.get()->map(frame_.planes[i], *pitches[i]));
            if (!*pointers[i]) {
                ok_ = false;
                return;
            }
            mapped_ = i + 1;
        }
    }
    ~FrameWriter() { unmap(); }

    bool ok() const { return ok_; }
    const DecodeTarget& target() const { return target_; }
    // Puede esperar a que exista el dispositivo (solo al arrancar).
    StagingFrame take() {
        VISOR_TRACE_SCOPE("StagingFinish");
        unmap();
        if (memory_[0] || memory_[1]) {
            const GpuDevice& gpu = waitDevice();
            createStaging(gpu);
            const uint8_t* sources[4] = {target_.data, target_.planes[0], target_.planes[1], target_.planes[2]};
            const uint32_t pitches[4] = {target_.pitch, target_.planePitch[0], target_.planePitch[1], target_.planePitch[2]};
            for (size_t i = 0; i < frame_.planes.size(); ++i) {
                if (!frame_.planes[i].texture)
                    continue;
                uint32_t pitch = 0;
                auto* dst = static_cast<uint8_t*>(gpu.map(frame_.planes[i], pitch));
                if (!dst)
                    throw std::runtime_error("map");
                const size_t row = size_t(sizes_[i].width) * sizes_[i].bytesPerPixel;
                for (uint32_t y = 0; y < sizes_[i].height; ++y)
                    std::memcpy(dst + size_t(y) * pitch, sources[i] + size_t(y) * pitches[i], row);
                gpu.unmap(frame_.planes[i]);
                memory_[i].reset();
            }
        }
        return std::move(frame_);
    }

private:
    const GpuDevice& waitDevice() const {
        VISOR_TRACE_SCOPE("WaitDevice");
        return *gpu_.get();
    }

    struct PlaneSize {
        uint32_t width = 0, height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        uint32_t bytesPerPixel = 0;
    };

    void createStaging(const GpuDevice& gpu) {
        for (const PlaneSize& size : sizes_) {
            if (frame_.yuv || frame_.planes.empty())
                frame_.planes.push_back(size.width ? gpu.createStaging(size.width, size.height, size.format) : StagingImage{});
            if (!frame_.yuv)
                break;
        }
    }

    void unmap() {
        for (size_t i = 0; i < mapped_; ++i) {
            if (frame_.planes[i].texture)
                gpu_.get()->unmap(frame_.planes[i]);
        }
        mapped_ = 0;
    }

    const GpuFuture& gpu_;
    PlaneSize sizes_[4];
    std::unique_ptr<uint8_t[]> memory_[4];  // RAM provisional (dispositivo aún sin crear)
    StagingFrame frame_;
    DecodeTarget target_{};
    size_t mapped_ = 0;
    bool ok_ = true;
};

// Fotogramas de una animación, cada uno en sus texturas staging.
void DecodeFrames(const GpuFuture& gpu, IDecoder& decoder, const std::optional<YuvLayout>& yuv, PixelFormat format,
                  DecodeOutput& out, const std::stop_token& stop) {
    const uint64_t frameBytes = uint64_t(out.info.width) * out.info.height * BytesPerPixel(format);
    for (;;) {
        if (!out.frames.empty() && uint64_t(out.frames.size() + 1) * frameBytes > kMaxAnimationBytes) {
            out.info.truncatedAnimation = true;
            return;
        }
        FrameWriter writer(gpu, out.info.width, out.info.height, yuv, format);
        if (!writer.ok()) {
            out.error = i18n::Text(i18n::S::MapFailed);
            return;
        }
        uint32_t delayMs = 0;
        const FrameResult result = SafeDecodeNextFrame(decoder, writer.target(), delayMs, stop);
        if (result != FrameResult::Frame) {
            if (out.frames.empty())
                out.error = i18n::Text(i18n::S::DecodeFailed);
            return;
        }
        out.frames.push_back(writer.take());
        out.frames.back().delayMs = delayMs;
        if (stop.stop_requested())
            return;
    }
}

// Solo los píxeles, sin abrir el archivo ni leer su cabecera.
bool DecodePixels(IDecoder& decoder, const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) {
    VISOR_TRACE_SCOPE("DecodePixels", TraceLoggingUInt32(denominator, "denominator"));
    return SafeDecode(decoder, target, denominator, stop);
}

// Píxeles por píxel lógico con los que una imagen ajustada a esa pantalla, en cualquier orientación, tiene al menos
// uno por píxel de pantalla.
double ScreenFit(const DecodeJob& job, const ImageInfo& info) {
    const double w = info.width, h = info.height;
    return std::max(std::min(job.minWidth / w, job.minHeight / h), std::min(job.minWidth / h, job.minHeight / w));
}

// Imagen vectorial: entera al tamaño de la pantalla, o la zona pedida a su escala.
void DecodeVector(const GpuFuture& gpu, const DecodeJob& job, IDecoder& decoder, DecodeOutput& out, const std::stop_token& stop) {
    VectorRegion region = job.region;
    if (job.kind != DecodeKind::Detail) {
        out.kind = DecodeKind::Full;
        const double fit = std::min(ScreenFit(job, out.info), double(ViewState::MaxZoom()));
        const auto side = [&](uint32_t size) {
            return uint32_t(std::clamp(std::round(size * fit), 1.0, double(D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION)));
        };
        region = {};
        region.width = side(out.info.width);
        region.height = side(out.info.height);
        region.scaleX = double(region.width) / out.info.width;
        region.scaleY = double(region.height) / out.info.height;
    }
    out.region = region;
    VISOR_TRACE_SCOPE("DecodeVector", TraceLoggingUInt32(region.width, "width"), TraceLoggingUInt32(region.height, "height"));
    FrameWriter writer(gpu, region.width, region.height, std::nullopt);
    if (writer.ok() && SafeDecodeRegion(decoder, writer.target(), region, stop))
        out.frames.push_back(writer.take());
    else
        out.error = i18n::Text(i18n::S::DecodeFailed);
    out.keepsMoving = decoder.keepsMoving();
}

// Archivo → decodificador → textura staging mapeada. Se ejecuta en un hilo de trabajo.
DecodeOutput Run(const GpuFuture& gpu, const DecodeJob& job, bool hdrOutput, bool dark, const std::stop_token& stop) {
    DecodeOutput out;
    out.path = job.path;
    out.kind = job.kind;
    out.hdrMode = hdrOutput;
    out.dark = dark;
    VISOR_TRACE_SCOPE("Decode", TraceLoggingWideString(job.path.c_str() + job.path.find_last_of(L"\\/") + 1, "file"),
                      TraceLoggingBoolean(job.kind == DecodeKind::Preview, "preview"),
                      TraceLoggingBoolean(job.prefetch, "prefetch"), TraceLoggingInt32(job.priority, "priority"));
    const auto start = Clock::now();
    try {
        MappedFile file;
        auto decoder = file.open(job.path) ? CreateDecoder(file.bytes(), file.handle(), stop, dark) : nullptr;
        if (!file.bytes().data()) {
            out.error = i18n::Text(i18n::S::OpenFailed);
        } else if (!decoder) {
            out.error = i18n::Text(i18n::S::Unsupported);
        } else if (!SafeReadInfo(*decoder, out.info)) {
            out.error = i18n::Text(i18n::S::Corrupt);
        } else if (out.info.vector) {
            DecodeVector(gpu, job, *decoder, out, stop);
        } else if (job.kind == DecodeKind::Detail) {
            out.error = i18n::Text(i18n::S::Unsupported);  // el archivo ha cambiado y ya no es vectorial
        } else if (uint32_t pw = 0, ph = 0; job.kind == DecodeKind::Preview && !out.info.animated &&
                                            (out.info.width > job.minWidth || out.info.height > job.minHeight) &&
                                            decoder->embeddedPreview(pw, ph)) {
            // Vista previa que trae el archivo (MPF): unos milisegundos frente a cientos de la imagen.
            FrameWriter writer(gpu, pw, ph, std::nullopt);
            if (writer.ok() && SafeDecodeEmbeddedPreview(*decoder, writer.target(), stop))
                out.frames.push_back(writer.take());
            else
                out.skipped = true;  // decide la completa
        } else {
            uint32_t denominator = 1;
            if (job.kind == DecodeKind::Preview && !out.info.animated) {
                // La escala más pequeña que, ajustada a la pantalla (en cualquier orientación), todavía tiene al
                // menos un píxel por píxel de pantalla: con la vista ajustada se ve igual que la completa.
                const double fit = ScreenFit(job, out.info);
                while (denominator * 2 <= decoder->maxScaleDenominator() && denominator * 2 * fit <= 1.0)
                    denominator *= 2;
            }
            // Sin reducción posible (ya cabe en la pantalla, el formato no escala, animación): la completa.
            if (denominator == 1)
                out.kind = DecodeKind::Full;
            const uint32_t width = ScaledSize(out.info.width, denominator);
            const uint32_t height = ScaledSize(out.info.height, denominator);
            const bool huge = width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
                              uint64_t(width) * height > kTiledFromPixels;
            std::optional<YuvLayout> yuv;
            if (YuvLayout layout; !out.skipped && !huge && decoder->yuvLayout(denominator, layout))
                yuv = layout;
            // Pantalla HDR: las imágenes HDR van en float 16, sin tone-mapping (lo hace el compositor final).
            const bool hdr = hdrOutput && out.info.hdr && !huge && decoder->supportsHdrOutput();
            const PixelFormat format = hdr ? PixelFormat::Rgba16F : PixelFormat::Bgra8;
            if (yuv)
                yuv->hdrOutput = hdr;
            if (out.skipped) {
            } else if (huge && (out.kind == DecodeKind::Preview || out.info.animated)) {
                out.error = i18n::Text(i18n::S::TooLargeView);
            } else if (huge && job.prefetch) {
                out.skipped = true;  // ~1 GB por imagen: no se precarga
            } else if (huge && uint64_t(width) * height > kMaxTiledPixels) {
                out.error = i18n::Text(i18n::S::Gigapixel);
            } else if (huge) {
                // Teselada: se decodifica en RAM y la GPU recibe solo la vista general y los tiles visibles.
                auto pyramid = TilePyramid::Allocate(width, height);
                if (!pyramid) {
                    out.error = i18n::Text(i18n::S::OutOfMemory);
                } else {
                    DecodeTarget target{pyramid->base(), uint32_t(pyramid->pitch())};
                    target.section = pyramid->section();
                    if (DecodePixels(*decoder, target, 1, stop) && !stop.stop_requested()) {
                        VISOR_TRACE_SCOPE("BuildLevels");
                        pyramid->buildLevels();
                        out.tiled = std::move(pyramid);
                    } else {
                        out.error = i18n::Text(i18n::S::DecodeFailed);
                    }
                }
            } else if (out.info.animated) {
                DecodeFrames(gpu, *decoder, yuv, format, out, stop);
            } else {
                FrameWriter writer(gpu, width, height, yuv, format);
                if (writer.ok() && DecodePixels(*decoder, writer.target(), denominator, stop))
                    out.frames.push_back(writer.take());
                else
                    out.error = i18n::Text(i18n::S::DecodeFailed);
            }
        }
    } catch (...) {
        out.error = i18n::Text(i18n::S::InternalError);
    }
    if (!out.error.empty()) {
        out.frames.clear();
        out.tiled.reset();
    }
    out.ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    VISOR_TRACE_MARK("DecodeResult", TraceLoggingWideString(job.path.c_str() + job.path.find_last_of(L"\\/") + 1, "file"),
                     TraceLoggingWideString(out.info.format, "format"), TraceLoggingUInt32(out.info.width, "width"),
                     TraceLoggingUInt32(out.info.height, "height"), TraceLoggingBoolean(out.kind == DecodeKind::Preview, "preview"),
                     TraceLoggingBoolean(job.prefetch, "prefetch"), TraceLoggingBoolean(stop.stop_requested(), "cancelled"),
                     TraceLoggingBoolean(!out.error.empty(), "failed"), TraceLoggingFloat64(out.ms, "ms"));
    return out;
}

// Precargas a la vez: cada una retiene una staging del tamaño de la imagen (150 MB con 38 MP) hasta subirla.
// La imagen actual no tiene límite.
constexpr size_t kMaxPrefetchInFlight = 2;

bool Same(const std::wstring& path, DecodeKind kind, const DecodeJob& job) {
    return job.kind == kind && job.path == path;
}

}  // namespace

DecodeScheduler::DecodeScheduler(GpuFuture gpu, std::function<void()> onResult)
    : gpu_(std::move(gpu)), onResult_(std::move(onResult)) {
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

void DecodeScheduler::setJobs(std::vector<DecodeJob> jobs, const std::vector<std::wstring>& keepRunning) {
    std::lock_guard lock(mutex_);
    for (auto& running : running_) {
        const bool wanted = std::ranges::any_of(jobs, [&](const DecodeJob& j) { return Same(running.path, running.kind, j); }) ||
                            std::ranges::find(keepRunning, running.path) != keepRunning.end();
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

bool DecodeScheduler::hasResults() {
    std::lock_guard lock(mutex_);
    return !results_.empty();
}

bool DecodeScheduler::idle() {
    std::lock_guard lock(mutex_);
    return queue_.empty() && running_.empty();
}

std::vector<DecodeOutput> DecodeScheduler::takeResults() {
    std::lock_guard lock(mutex_);
    return std::exchange(results_, {});
}

bool DecodeScheduler::runnable(const DecodeJob& job) const {
    return !job.prefetch ||
           size_t(std::ranges::count_if(running_, [](const Running& r) { return r.prefetch; })) < kMaxPrefetchInFlight;
}

void DecodeScheduler::workerLoop(std::stop_token stop) {
    const auto com = wil::CoInitializeEx(COINIT_MULTITHREADED);  // WIC
    std::unique_lock lock(mutex_);
    for (;;) {
        if (!wake_.wait(lock, stop, [&] { return std::ranges::any_of(queue_, [&](const DecodeJob& j) { return runnable(j); }); }))
            return;
        auto best = queue_.end();
        for (auto it = queue_.begin(); it != queue_.end(); ++it) {
            if (runnable(*it) && (best == queue_.end() || it->priority < best->priority))
                best = it;
        }
        const DecodeJob job = std::move(*best);
        queue_.erase(best);
        const auto running = running_.insert(running_.end(), Running{job.path, job.kind, job.prefetch, {}});
        const std::stop_token jobStop = running->stop.get_token();

        lock.unlock();
        DecodeOutput out = [&] {
            // Las precargas no se reparten entre hilos: al pasar imágenes deprisa quitaban procesador al dibujo.
            std::optional<UndividedScope> undivided;
            if (job.prefetch)
                undivided.emplace();
            return Run(gpu_, job, hdrOutput_, dark_, jobStop);
        }();
        lock.lock();

        running_.erase(running);
        if (job.prefetch)
            wake_.notify_all();  // queda sitio para otra precarga
        if (stop.stop_requested())
            continue;
        if (jobStop.stop_requested()) {
            // Cancelado: sin resultado, pero si era lo último en marcha se avisa igual (la UI libera memoria al
            // quedarse sin trabajo).
            if (queue_.empty() && running_.empty()) {
                lock.unlock();
                onResult_();
                lock.lock();
            }
            continue;
        }
        results_.push_back(std::move(out));
        lock.unlock();
        onResult_();
        lock.lock();
    }
}
