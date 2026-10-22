#include "pipeline/DecodeScheduler.h"

#include "pipeline/MappedFile.h"

#include <wil/com.h>
#include <wil/resource.h>

#include <algorithm>
#include <chrono>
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
        unmap();
        if (memory_[0] || memory_[1]) {
            const GpuDevice& gpu = *gpu_.get();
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
            out.error = L"No se pudo mapear la textura.";
            return;
        }
        uint32_t delayMs = 0;
        const FrameResult result = SafeDecodeNextFrame(decoder, writer.target(), delayMs, stop);
        if (result != FrameResult::Frame) {
            if (out.frames.empty())
                out.error = L"No se pudo decodificar la imagen.";
            return;
        }
        out.frames.push_back(writer.take());
        out.frames.back().delayMs = delayMs;
        if (stop.stop_requested())
            return;
    }
}

constexpr uint32_t kThumbnailSize = 256;
constexpr uint64_t kMaxThumbnailSourcePixels = 64'000'000;

// Miniatura: decodifica a la menor escala que aún cubre kThumbnailSize (en RAM, no en la textura,
// porque hay que leerla para reducirla), promedia por áreas a ≤ 256 px y la deja en una staging.
void MakeThumbnail(const GpuFuture& gpuFuture, IDecoder& decoder, DecodeOutput& out, const std::stop_token& stop) {
    uint32_t denominator = 1;
    while (denominator * 2 <= decoder.maxScaleDenominator() && !out.info.animated &&
           ScaledSize(out.info.width, denominator * 2) >= kThumbnailSize &&
           ScaledSize(out.info.height, denominator * 2) >= kThumbnailSize)
        denominator *= 2;
    const uint32_t sw = ScaledSize(out.info.width, denominator), sh = ScaledSize(out.info.height, denominator);
    if (uint64_t(sw) * sh > kMaxThumbnailSourcePixels) {
        out.skipped = true;  // gigante sin decodificación reducida: la tira muestra un hueco
        return;
    }
    std::vector<uint8_t> pixels(size_t(sw) * sh * 4);
    const DecodeTarget source{pixels.data(), sw * 4};
    uint32_t delay = 0;
    const bool ok = out.info.animated ? SafeDecodeNextFrame(decoder, source, delay, stop) == FrameResult::Frame
                                      : SafeDecode(decoder, source, denominator, stop);
    if (!ok) {
        out.error = L"Sin miniatura.";
        return;
    }

    const GpuDevice& gpu = *gpuFuture.get();  // al arrancar, espera a que exista el dispositivo
    const float fit = std::min(1.0f, float(kThumbnailSize) / float(std::max(sw, sh)));
    const uint32_t tw = std::max(1u, uint32_t(sw * fit + 0.5f)), th = std::max(1u, uint32_t(sh * fit + 0.5f));
    StagingFrame frame;
    frame.width = tw;
    frame.height = th;
    frame.planes.push_back(gpu.createStaging(tw, th));
    uint32_t pitch = 0;
    auto* data = static_cast<uint8_t*>(gpu.map(frame.planes[0], pitch));
    if (!data) {
        out.error = L"Sin miniatura.";
        return;
    }
    auto unmap = wil::scope_exit([&] { gpu.unmap(frame.planes[0]); });
    std::vector<uint8_t> row(size_t(tw) * 4);
    for (uint32_t y = 0; y < th; ++y) {
        const uint32_t y0 = y * sh / th, y1 = std::max(y0 + 1, (y + 1) * sh / th);
        for (uint32_t x = 0; x < tw; ++x) {
            const uint32_t x0 = x * sw / tw, x1 = std::max(x0 + 1, (x + 1) * sw / tw);
            uint32_t sum[4] = {};
            for (uint32_t sy = y0; sy < y1; ++sy) {
                const uint8_t* p = pixels.data() + (size_t(sy) * sw + x0) * 4;
                for (uint32_t sx = x0; sx < x1; ++sx, p += 4)
                    sum[0] += p[0], sum[1] += p[1], sum[2] += p[2], sum[3] += p[3];
            }
            const uint32_t n = (x1 - x0) * (y1 - y0);
            for (int c = 0; c < 4; ++c)
                row[size_t(x) * 4 + c] = uint8_t((sum[c] + n / 2) / n);
        }
        std::memcpy(data + size_t(y) * pitch, row.data(), row.size());
    }
    unmap.reset();
    out.frames.push_back(std::move(frame));
}

// Archivo → decodificador → textura staging mapeada. Se ejecuta en un hilo de trabajo.
DecodeOutput Run(const GpuFuture& gpu, const DecodeJob& job, bool hdrOutput, const std::stop_token& stop) {
    DecodeOutput out;
    out.path = job.path;
    out.kind = job.kind;
    out.hdrMode = hdrOutput;
    const auto start = Clock::now();
    try {
        MappedFile file;
        auto decoder = file.open(job.path) ? CreateDecoder(file.bytes(), file.handle()) : nullptr;
        if (!file.bytes().data()) {
            out.error = L"No se pudo abrir el archivo.";
        } else if (!decoder) {
            out.error = L"Formato no soportado todavía.";
        } else if (job.kind == DecodeKind::Preview && decoder->maxScaleDenominator() < 4) {
            out.skipped = true;  // el formato no escala: ni siquiera se lee la cabecera
        } else if (!SafeReadInfo(*decoder, out.info)) {
            out.error = L"El archivo está dañado o usa una variante no soportada.";
        } else if (job.kind == DecodeKind::Thumbnail) {
            MakeThumbnail(gpu, *decoder, out, stop);
        } else {
            uint32_t denominator = 1;
            if (job.kind == DecodeKind::Preview && out.info.animated) {
                out.skipped = true;
            } else if (job.kind == DecodeKind::Preview) {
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
            } else if (huge && (job.kind == DecodeKind::Preview || out.info.animated)) {
                out.error = L"Imagen demasiado grande para esta vista.";
            } else if (huge && job.prefetch) {
                out.skipped = true;  // ~1 GB por imagen: no se precarga
            } else if (huge && uint64_t(width) * height > kMaxTiledPixels) {
                out.error = L"Imagen de más de 1 gigapíxel: no se puede abrir.";
            } else if (huge) {
                // Teselada: se decodifica en RAM y la GPU recibe solo la vista general y los tiles visibles.
                auto pyramid = TilePyramid::Allocate(width, height);
                if (!pyramid) {
                    out.error = L"No hay memoria suficiente para esta imagen.";
                } else {
                    DecodeTarget target{pyramid->base(), uint32_t(pyramid->pitch())};
                    target.section = pyramid->section();
                    if (SafeDecode(*decoder, target, 1, stop) && !stop.stop_requested()) {
                        pyramid->buildLevels();
                        out.tiled = std::move(pyramid);
                    } else {
                        out.error = L"No se pudo decodificar la imagen.";
                    }
                }
            } else if (out.info.animated) {
                DecodeFrames(gpu, *decoder, yuv, format, out, stop);
            } else {
                FrameWriter writer(gpu, width, height, yuv, format);
                if (writer.ok() && SafeDecode(*decoder, writer.target(), denominator, stop))
                    out.frames.push_back(writer.take());
                else
                    out.error = L"No se pudo decodificar la imagen.";
            }
        }
    } catch (...) {
        out.error = L"Error interno al cargar la imagen.";
    }
    if (!out.error.empty()) {
        out.frames.clear();
        out.tiled.reset();
    }
    out.ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    return out;
}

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
    const auto com = wil::CoInitializeEx(COINIT_MULTITHREADED);  // WIC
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
        DecodeOutput out = Run(gpu_, job, hdrOutput_, jobStop);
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
