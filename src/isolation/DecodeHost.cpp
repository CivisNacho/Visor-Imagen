#include "isolation/DecodeHost.h"

#include "app/Trace.h"
#include "i18n/Strings.h"

#include <wil/result.h>

#include <atomic>
#include <cstring>
#include <format>
#include <string>

namespace {

std::wstring HostPath() {
    wchar_t path[MAX_PATH * 4];
    const DWORD length = GetModuleFileNameW(nullptr, path, DWORD(std::size(path)));
    std::wstring exe(path, length);
    return exe.substr(0, exe.find_last_of(L'\\') + 1) + L"VisorDecode.exe";
}

// Copia del token del proceso sin privilegios y con nivel de integridad bajo: el hijo puede leer,
// pero no escribir en los archivos del usuario ni en procesos de integridad media.
wil::unique_handle LowIntegrityToken() {
    wil::unique_handle token, restricted;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT,
                          token.put()) ||
        !CreateRestrictedToken(token.get(), DISABLE_MAX_PRIVILEGE, 0, nullptr, 0, nullptr, 0, nullptr, restricted.put()))
        return {};
    SID_IDENTIFIER_AUTHORITY authority = SECURITY_MANDATORY_LABEL_AUTHORITY;
    PSID low = nullptr;
    if (!AllocateAndInitializeSid(&authority, 1, SECURITY_MANDATORY_LOW_RID, 0, 0, 0, 0, 0, 0, 0, &low))
        return {};
    TOKEN_MANDATORY_LABEL label{{low, SE_GROUP_INTEGRITY}};
    const BOOL ok = SetTokenInformation(restricted.get(), TokenIntegrityLevel, &label, sizeof(label) + GetLengthSid(low));
    FreeSid(low);
    return ok ? std::move(restricted) : wil::unique_handle{};
}

wil::unique_handle CreateSection(uint64_t bytes) {
    return wil::unique_handle(
        CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, DWORD(bytes >> 32), DWORD(bytes), nullptr));
}

}  // namespace

std::unique_ptr<HostProcess> HostProcess::Launch(HANDLE job) {
    VISOR_TRACE_SCOPE("HostLaunch");
    static std::atomic<uint32_t> counter;
    const std::wstring name = std::format(L"\\\\.\\pipe\\visor-decode-{}-{}", GetCurrentProcessId(), counter++);
    std::unique_ptr<HostProcess> host(new HostProcess());
    host->pipe_.reset(CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                       PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1,
                                       4096, 4096, 0, nullptr));
    if (!host->pipe_)
        return nullptr;
    SECURITY_ATTRIBUTES inheritable{sizeof(inheritable), nullptr, TRUE};
    wil::unique_hfile childEnd(
        CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, &inheritable, OPEN_EXISTING, 0, nullptr));
    if (!childEnd)
        return nullptr;
    OVERLAPPED connect{};
    connect.hEvent = host->event_.get();
    if (!ConnectNamedPipe(host->pipe_.get(), &connect) && GetLastError() != ERROR_PIPE_CONNECTED)
        return nullptr;

    const auto token = LowIntegrityToken();
    if (!token)
        return nullptr;

    // Solo se hereda el extremo del pipe; mitigaciones y prohibición de crear procesos.
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 3, 0, &size);
    std::vector<uint8_t> storage(size);
    auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(attributes, 3, 0, &size))
        return nullptr;
    auto deleteAttributes = wil::scope_exit([&] { DeleteProcThreadAttributeList(attributes); });
    HANDLE inherited[] = {childEnd.get()};
    DWORD64 mitigations = PROCESS_CREATION_MITIGATION_POLICY_PROHIBIT_DYNAMIC_CODE_ALWAYS_ON |
                          PROCESS_CREATION_MITIGATION_POLICY_EXTENSION_POINT_DISABLE_ALWAYS_ON |
                          PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_REMOTE_ALWAYS_ON |
                          PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_LOW_LABEL_ALWAYS_ON |
                          PROCESS_CREATION_MITIGATION_POLICY_STRICT_HANDLE_CHECKS_ALWAYS_ON |
                          PROCESS_CREATION_MITIGATION_POLICY_WIN32K_SYSTEM_CALL_DISABLE_ALWAYS_ON;
    DWORD childPolicy = PROCESS_CREATION_CHILD_PROCESS_RESTRICTED;
    if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof(inherited), nullptr, nullptr) ||
        !UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY, &mitigations, sizeof(mitigations), nullptr, nullptr) ||
        !UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_CHILD_PROCESS_POLICY, &childPolicy, sizeof(childPolicy), nullptr, nullptr))
        return nullptr;

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.lpAttributeList = attributes;
    const std::wstring exe = HostPath();
    std::wstring command = std::format(L"\"{}\" --pipe {}", exe, reinterpret_cast<uintptr_t>(childEnd.get()));
    if (!CreateProcessAsUserW(token.get(), exe.c_str(), command.data(), nullptr, nullptr, TRUE,
                              CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
                              &startup.StartupInfo, &host->info_))
        return nullptr;
    if (!AssignProcessToJobObject(job, host->info_.hProcess)) {
        TerminateProcess(host->info_.hProcess, 1);
        return nullptr;
    }
    ResumeThread(host->info_.hThread);
    return host;
}

HostProcess::~HostProcess() {
    // El hijo no guarda nada: se termina sin esperar a que salga por su cuenta.
    kill();
}

void HostProcess::kill() {
    if (alive_ && info_.hProcess)
        TerminateProcess(info_.hProcess, 1);
    alive_ = false;
}

uint64_t HostProcess::share(HANDLE handle, DWORD access) const {
    HANDLE remote = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), handle, info_.hProcess, &remote, access, FALSE,
                         access ? 0 : DUPLICATE_SAME_ACCESS))
        return 0;
    return reinterpret_cast<uintptr_t>(remote);
}

bool HostProcess::transfer(void* data, DWORD size, bool write) {
    auto* p = static_cast<uint8_t*>(data);
    while (size > 0) {
        OVERLAPPED overlapped{};
        overlapped.hEvent = event_.get();
        const BOOL started = write ? WriteFile(pipe_.get(), p, size, nullptr, &overlapped)
                                   : ReadFile(pipe_.get(), p, size, nullptr, &overlapped);
        if (!started && GetLastError() != ERROR_IO_PENDING)
            return false;
        const HANDLE handles[] = {event_.get(), cancel_.get(), info_.hProcess};
        if (WaitForMultipleObjects(DWORD(std::size(handles)), handles, FALSE, INFINITE) != WAIT_OBJECT_0) {
            DWORD ignored = 0;
            CancelIoEx(pipe_.get(), &overlapped);
            GetOverlappedResult(pipe_.get(), &overlapped, &ignored, TRUE);
            return false;
        }
        DWORD done = 0;
        if (!GetOverlappedResult(pipe_.get(), &overlapped, &done, FALSE) || done == 0)
            return false;
        p += done;
        size -= done;
    }
    return true;
}

bool HostProcess::call(const HostRequest& request, HostReply& reply, const std::stop_token& stop, std::span<const VectorRegion::Click> clicks) {
    VISOR_TRACE_SCOPE("HostCall", TraceLoggingUInt32(uint32_t(request.op), "op"));
    cancel_.ResetEvent();
    const std::stop_callback onStop(stop, [this] { cancel_.SetEvent(); });
    HostRequest copy = request;
    copy.clicks = uint32_t(clicks.size());
    std::vector<VectorRegion::Click> sent(clicks.begin(), clicks.end());
    bool ok = alive_ && transfer(&copy, sizeof(copy), true) && transfer(sent.data(), DWORD(sent.size() * sizeof(sent[0])), true) &&
              transfer(&reply, sizeof(reply), false);
    while (ok && reply.magic == kHostMagic && reply.imageBytes)
        ok = lendImage(reply.imageBytes, stop) && transfer(&reply, sizeof(reply), false);
    if (ok && reply.magic == kHostMagic)
        return true;
    kill();
    return false;
}

bool HostProcess::lendImage(uint64_t bytes, const std::stop_token& stop) {
    HostRequest request;
    request.op = HostOp::Image;
    // El tamaño lo dice el hijo, que lee un archivo cualquiera: no se le da más que lo que cabe en un SVG descomprimido.
    constexpr uint64_t kMaxEncodedBytes = uint64_t(512) << 20;
    const auto encodedSection = bytes && bytes <= kMaxEncodedBytes ? CreateSection(bytes) : wil::unique_handle{};
    request.handle = encodedSection ? share(encodedSection.get(), FILE_MAP_READ | FILE_MAP_WRITE) : 0;
    if (!request.handle)
        return transfer(&request, sizeof(request), true);  // sin sitio para ella: el hijo sigue sin la imagen
    HostReply reply;
    if (!transfer(&request, sizeof(request), true) || !transfer(&reply, sizeof(reply), false) || !reply.ok)
        return false;

    // Se decodifica una copia: el hijo podría seguir cambiando la sección.
    std::vector<uint8_t> encoded;
    if (const wil::unique_mapview_ptr<uint8_t> view(static_cast<uint8_t*>(MapViewOfFile(encodedSection.get(), FILE_MAP_READ, 0, 0, 0))); view)
        encoded.assign(view.get(), view.get() + bytes);
    request.handle = 0;
    wil::unique_handle pixels;
    ImageInfo info;
    // Sin archivo, los formatos del proceso aislado no se abren: un SVG no puede pedir otro.
    const auto decoder = CreateDecoder(encoded, nullptr, stop);
    // Como mucho una textura: el pitch cabe en 32 bits y la sección no pasa de 1 GB.
    constexpr uint32_t kMaxSide = 16384;
    constexpr uint64_t kMaxPixels = 100'000'000;
    if (decoder && SafeReadInfo(*decoder, info) && info.width && info.height && info.width <= kMaxSide &&
        info.height <= kMaxSide && uint64_t(info.width) * info.height <= kMaxPixels)
        pixels = CreateSection(uint64_t(info.width) * info.height * 4);
    if (const wil::unique_mapview_ptr<uint8_t> view(
            pixels ? static_cast<uint8_t*>(MapViewOfFile(pixels.get(), FILE_MAP_WRITE, 0, 0, 0)) : nullptr); view) {
        const DecodeTarget target{view.get(), info.width * 4};
        uint32_t delay = 0;
        if (info.animated ? SafeDecodeNextFrame(*decoder, target, delay, stop) == FrameResult::Frame
                          : SafeDecode(*decoder, target, 1, stop))
            request.handle = share(pixels.get(), FILE_MAP_READ);
        request.width = info.width;
        request.height = info.height;
        request.orientation = info.orientation;
    }
    return transfer(&request, sizeof(request), true);
}

HostPool& HostPool::Instance() {
    static HostPool pool;
    return pool;
}

HostPool::HostPool() {
    job_.reset(CreateJobObjectW(nullptr, nullptr));
    THROW_LAST_ERROR_IF(!job_);
    // Se matan al cerrar el visor, sin diálogos de error, con memoria acotada y sin acceso a la UI.
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION |
                                              JOB_OBJECT_LIMIT_ACTIVE_PROCESS | JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    limits.BasicLimitInformation.ActiveProcessLimit = kMaxHosts;
    limits.ProcessMemoryLimit = SIZE_T(3) << 30;
    THROW_IF_WIN32_BOOL_FALSE(SetInformationJobObject(job_.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)));
    JOBOBJECT_BASIC_UI_RESTRICTIONS ui{JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS |
                                       JOB_OBJECT_UILIMIT_EXITWINDOWS | JOB_OBJECT_UILIMIT_GLOBALATOMS |
                                       JOB_OBJECT_UILIMIT_HANDLES | JOB_OBJECT_UILIMIT_READCLIPBOARD |
                                       JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS | JOB_OBJECT_UILIMIT_WRITECLIPBOARD};
    THROW_IF_WIN32_BOOL_FALSE(SetInformationJobObject(job_.get(), JobObjectBasicUIRestrictions, &ui, sizeof(ui)));
}

std::unique_ptr<HostProcess> HostPool::acquire(const std::stop_token& stop) {
    VISOR_TRACE_SCOPE("HostAcquire");
    std::unique_lock lock(mutex_);
    if (!available_.wait(lock, stop, [&] { return !idle_.empty() || live_ < kMaxHosts; }))
        return nullptr;
    if (!idle_.empty()) {
        auto host = std::move(idle_.back());
        idle_.pop_back();
        return host;
    }
    ++live_;
    lock.unlock();
    auto host = HostProcess::Launch(job_.get());
    if (!host) {
        lock.lock();
        --live_;
        available_.notify_one();
    }
    return host;
}

void HostPool::prewarm() {
    {
        std::lock_guard lock(mutex_);
        if (!idle_.empty() || live_ >= kMaxHosts || prewarming_)
            return;
        prewarming_ = true;
        ++live_;
    }
    prewarmer_ = std::jthread([this] {
        auto host = HostProcess::Launch(job_.get());
        std::lock_guard lock(mutex_);
        prewarming_ = false;
        if (host)
            idle_.push_back(std::move(host));
        else
            --live_;
        available_.notify_one();
    });
}

void HostPool::releaseIdle() {
    prewarmer_ = {};  // si se está lanzando uno, se espera a tenerlo para terminarlo también
    std::vector<std::unique_ptr<HostProcess>> idle;  // se terminan fuera del mutex
    std::lock_guard lock(mutex_);
    idle.swap(idle_);
    live_ -= int(idle.size());
    available_.notify_all();
}

void HostPool::release(std::unique_ptr<HostProcess> host) {
    std::lock_guard lock(mutex_);
    if (host && host->alive())
        idle_.push_back(std::move(host));
    else
        --live_;
    available_.notify_one();
}

IsolatedDecoder::~IsolatedDecoder() {
    if (host_)
        HostPool::Instance().release(std::move(host_));
}

bool IsolatedDecoder::readInfo(ImageInfo& info) {
    host_ = HostPool::Instance().acquire(stop_);
    if (!host_)
        return false;
    HostRequest request;
    request.op = HostOp::Open;
    request.dark = dark_;
    request.handle = host_->share(file_, 0);
    HostReply reply;
    if (!request.handle || !host_->call(request, reply, stop_) || !reply.ok)
        return false;

    width_ = reply.width;
    height_ = reply.height;
    maxDenominator_ = std::max(1u, reply.maxScaleDenominator);
    info.width = width_;
    info.height = height_;
    info.hasAlpha = reply.hasAlpha;
    info.orientation = reply.orientation >= 1 && reply.orientation <= 8 ? reply.orientation : 1;
    info.hdr = reply.hdr;
    info.peakNits = reply.peakNits;
    info.vector = reply.vector;
    info.animated = reply.animated;
    info.paperOnDark = reply.paperOnDark;
    info.paperOnLight = reply.paperOnLight;
    info.themed = reply.themed;
    hdrOutput_ = reply.hdrOutput;
    switch (reply.format) {
    case HostFormat::Psd: info.format = L"PSD"; break;
    case HostFormat::Psb: info.format = L"PSB"; break;
    case HostFormat::PsdThumbnail: info.format = i18n::Text(i18n::S::PsdThumbnail); break;
    case HostFormat::Heic: info.format = L"HEIC"; break;
    case HostFormat::Tiff: info.format = L"TIFF"; break;
    case HostFormat::Svg: info.format = L"SVG"; break;
    default: info.format = L"aislado"; break;
    }
    return width_ > 0 && height_ > 0;
}

bool IsolatedDecoder::decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) {
    HostRequest request;
    request.op = HostOp::Decode;
    request.denominator = denominator;
    return transfer(request, target, ScaledSize(width_, denominator), ScaledSize(height_, denominator), stop);
}

bool IsolatedDecoder::decodeRegion(const DecodeTarget& target, const VectorRegion& region, const std::stop_token& stop) {
    HostRequest request;
    request.op = HostOp::Region;
    request.x = region.x;
    request.y = region.y;
    request.scaleX = region.scaleX;
    request.scaleY = region.scaleY;
    request.width = region.width;
    request.height = region.height;
    request.time = region.time;
    return transfer(request, target, region.width, region.height, stop, region.clicks);
}

bool IsolatedDecoder::transfer(HostRequest request, const DecodeTarget& target, uint32_t width, uint32_t height,
                               const std::stop_token& stop, std::span<const VectorRegion::Click> clicks) {
    if (!host_ || !host_->alive())
        return false;
    // El destino ya es una sección compacta (imagen teselada): el hijo escribe en ella directamente.
    const uint32_t rowBytes = width * BytesPerPixel(target.format);
    const bool direct = target.section && target.pitch == rowBytes;
    const uint64_t bytes = uint64_t(rowBytes) * height;
    wil::unique_handle section;
    if (!direct) {
        section = CreateSection(bytes);
        if (!section)
            return false;
    }
    request.handle = host_->share(direct ? static_cast<HANDLE>(target.section) : section.get(), FILE_MAP_READ | FILE_MAP_WRITE);
    request.pitch = rowBytes;
    request.pixelFormat = uint32_t(target.format);
    HostReply reply;
    if (!request.handle || !host_->call(request, reply, stop, clicks) || !reply.ok)
        return false;
    moves_ = reply.animated;
    if (direct)
        return true;

    const auto* view = static_cast<const uint8_t*>(MapViewOfFile(section.get(), FILE_MAP_READ, 0, 0, 0));
    if (!view)
        return false;
    for (uint32_t y = 0; y < height; ++y)
        std::memcpy(target.data + size_t(y) * target.pitch, view + size_t(y) * rowBytes, rowBytes);
    UnmapViewOfFile(view);
    return true;
}
