#include "update/Updater.h"

#include <bcrypt.h>
#include <winhttp.h>
#include <wil/resource.h>
#include <wil/result.h>
#include <wil/stl.h>
#include <wil/win32_helpers.h>

#include <array>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <format>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

#if defined(_M_ARM64)
#define VISOR_ARCH "arm64"
#elif defined(_M_X64)
#define VISOR_ARCH "x64"
#else
#define VISOR_ARCH "x86"
#endif

constexpr wchar_t kReleases[] = L"" VISOR_UPDATE_URL;
constexpr wchar_t kSettings[] = L"Software\\" VISOR_NAME L"\\Updates";
constexpr wchar_t kUninstallKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\" VISOR_NAME;
constexpr std::string_view kPublicKey = VISOR_UPDATE_KEY;  // X e Y en hexadecimal; vacía: compilación sin actualizaciones
constexpr uint64_t kDay = 24ull * 60 * 60 * 10'000'000;    // en unidades de FILETIME
constexpr uint64_t kInterval = 30 * kDay;
constexpr size_t kMaxManifest = 4096;
constexpr uint64_t kMaxSetup = 256ull << 20;

using Bytes = std::vector<uint8_t>;
using Version = std::array<unsigned, 3>;

struct Release {
    Version version{};
    uint64_t size = 0;
    std::array<uint8_t, 32> hash{};
};

std::optional<Version> ParseVersion(std::string_view text) {
    Version version{};
    const char *at = text.data(), *const end = at + text.size();
    for (size_t i = 0; i < version.size(); ++i) {
        if (i > 0 && (at == end || *at++ != '.'))
            return std::nullopt;
        const auto [next, error] = std::from_chars(at, end, version[i]);
        if (error != std::errc())
            return std::nullopt;
        at = next;
    }
    return at == end ? std::optional(version) : std::nullopt;
}

std::wstring ToString(const Version& v) {
    return std::format(L"{}.{}.{}", v[0], v[1], v[2]);
}

const Version& Current() {
    static const Version version = ParseVersion(VISOR_VERSION).value();
    return version;
}

bool FromHex(std::string_view hex, std::span<uint8_t> out) {
    if (hex.size() != out.size() * 2)
        return false;
    for (size_t i = 0; i < out.size(); ++i) {
        const char* at = hex.data() + i * 2;
        const auto [next, error] = std::from_chars(at, at + 2, out[i], 16);
        if (error != std::errc() || next != at + 2)
            return false;
    }
    return true;
}

std::array<uint8_t, 32> Sha256(std::span<const uint8_t> data) {
    std::array<uint8_t, 32> hash;
    THROW_IF_NTSTATUS_FAILED(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, const_cast<PUCHAR>(data.data()), ULONG(data.size()),
                                        hash.data(), ULONG(hash.size())));
    return hash;
}

bool SignedByUs(std::string_view text, std::string_view signatureHex) {
    std::array<uint8_t, 64> signature;
    struct {
        BCRYPT_ECCKEY_BLOB header{BCRYPT_ECDSA_PUBLIC_P256_MAGIC, 32};
        std::array<uint8_t, 64> point;
    } blob;
    static_assert(sizeof(blob) == sizeof(BCRYPT_ECCKEY_BLOB) + 64);
    if (!FromHex(signatureHex, signature) || !FromHex(kPublicKey, blob.point))
        return false;
    wil::unique_bcrypt_key key;
    if (!BCRYPT_SUCCESS(BCryptImportKeyPair(BCRYPT_ECDSA_P256_ALG_HANDLE, nullptr, BCRYPT_ECCPUBLIC_BLOB, key.put(),
                                            reinterpret_cast<PUCHAR>(&blob), sizeof(blob), 0)))
        return false;
    auto hash = Sha256({reinterpret_cast<const uint8_t*>(text.data()), text.size()});
    return BCRYPT_SUCCESS(BCryptVerifySignature(key.get(), nullptr, hash.data(), ULONG(hash.size()), signature.data(),
                                                ULONG(signature.size()), 0));
}

// «visor-update-1 x64 1.2.0 4499968 <sha256>» y, en la línea siguiente, su firma. Vacío si algo no cuadra: la
// arquitectura va dentro de lo firmado para que no se pueda servir el manifiesto de otra.
std::optional<Release> ParseManifest(std::string_view manifest) {
    const auto take = [](std::string_view& text, char separator) {
        const size_t end = text.find(separator);
        const std::string_view part = text.substr(0, end);
        text.remove_prefix(end == text.npos ? text.size() : end + 1);
        return part;
    };
    std::string_view body = take(manifest, '\n');
    if (!SignedByUs(body, take(manifest, '\n')))
        return std::nullopt;
    if (take(body, ' ') != "visor-update-1" || take(body, ' ') != VISOR_ARCH)
        return std::nullopt;
    Release release;
    const auto version = ParseVersion(take(body, ' '));
    const std::string_view size = take(body, ' ');
    const auto [end, error] = std::from_chars(size.data(), size.data() + size.size(), release.size);
    if (!version || error != std::errc() || end != size.data() + size.size() || release.size == 0 || release.size > kMaxSetup ||
        !FromHex(body, release.hash))
        return std::nullopt;
    release.version = *version;
    return release;
}

// GET de hasta `limit` bytes. `progress` recibe lo descargado; si devuelve false, se abandona.
Bytes Get(const std::wstring& url, size_t limit, const std::function<bool(size_t)>& progress) {
    // Se enlaza en diferido (casi nunca hace falta) y solo vale la de Windows, no una que haya junto a Visor.exe.
    static const HMODULE winhttp = LoadLibraryExW(L"winhttp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    THROW_LAST_ERROR_IF_NULL(winhttp);
    URL_COMPONENTS parts{sizeof(parts)};
    parts.dwHostNameLength = parts.dwUrlPathLength = DWORD(-1);
    THROW_IF_WIN32_BOOL_FALSE(WinHttpCrackUrl(url.c_str(), 0, 0, &parts));
    const std::wstring host(parts.lpszHostName, parts.dwHostNameLength);

    const wil::unique_winhttp_hinternet session(
        WinHttpOpen(L"Visor", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    THROW_LAST_ERROR_IF(!session);
    const wil::unique_winhttp_hinternet connection(WinHttpConnect(session.get(), host.c_str(), parts.nPort, 0));
    THROW_LAST_ERROR_IF(!connection);
    const wil::unique_winhttp_hinternet request(
        WinHttpOpenRequest(connection.get(), L"GET", parts.lpszUrlPath, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                           parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0));
    THROW_LAST_ERROR_IF(!request);
    DWORD disable = WINHTTP_DISABLE_COOKIES;
    THROW_IF_WIN32_BOOL_FALSE(WinHttpSetOption(request.get(), WINHTTP_OPTION_DISABLE_FEATURE, &disable, sizeof(disable)));
    THROW_IF_WIN32_BOOL_FALSE(WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0));
    THROW_IF_WIN32_BOOL_FALSE(WinHttpReceiveResponse(request.get(), nullptr));
    DWORD status = 0, size = sizeof(status);
    THROW_IF_WIN32_BOOL_FALSE(WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                                  WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX));
    THROW_HR_IF(HTTP_E_STATUS_UNEXPECTED, status != HTTP_STATUS_OK);

    Bytes data;
    for (;;) {
        constexpr size_t kChunk = 64 << 10;
        const size_t had = data.size();
        data.resize(had + kChunk);
        DWORD read = 0;
        THROW_IF_WIN32_BOOL_FALSE(WinHttpReadData(request.get(), data.data() + had, DWORD(kChunk), &read));
        data.resize(had + read);
        THROW_HR_IF(E_BOUNDS, data.size() > limit);
        if (read == 0)
            return data;
        THROW_HR_IF(E_ABORT, !progress(data.size()));
    }
}

uint64_t NowTicks() {
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    return (uint64_t(now.dwHighDateTime) << 32) | now.dwLowDateTime;
}

template <class T>
T ReadNumber(const wchar_t* name, T missing) {
    T value{};
    DWORD size = sizeof(value);
    return RegGetValueW(HKEY_CURRENT_USER, kSettings, name, sizeof(T) == 8 ? RRF_RT_REG_QWORD : RRF_RT_REG_DWORD, nullptr, &value,
                        &size) == ERROR_SUCCESS
               ? value
               : missing;
}

template <class T>
void WriteNumber(const wchar_t* name, T value) {
    RegSetKeyValueW(HKEY_CURRENT_USER, kSettings, name, sizeof(T) == 8 ? REG_QWORD : REG_DWORD, &value, sizeof(value));
}

std::wstring ReadString(const wchar_t* key, const wchar_t* name) {
    wchar_t value[kMaxManifest];
    DWORD size = sizeof(value);
    return RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_SZ, nullptr, value, &size) == ERROR_SUCCESS ? value : L"";
}

void WriteString(const wchar_t* name, const std::wstring& value) {
    RegSetKeyValueW(HKEY_CURRENT_USER, kSettings, name, REG_SZ, value.c_str(), DWORD((value.size() + 1) * sizeof(wchar_t)));
}

// Ha llegado la fecha de la próxima consulta. Una fecha más lejana que el intervalo es de un reloj que iba adelantado.
bool Due() {
    const uint64_t now = NowTicks(), next = ReadNumber<uint64_t>(L"NextCheck", 0);
    return now >= next || next - now > kInterval;
}

// El último manifiesto con una versión nueva, tal como llegó: se vuelve a comprobar su firma cada vez.
std::string KnownManifest() {
    const std::wstring stored = ReadString(kSettings, L"Manifest");
    std::string manifest;
    for (const wchar_t c : stored)
        manifest += char(c);  // es ASCII; si no lo fuera, la firma no valdría
    return manifest;
}

}  // namespace

struct Updater::Operation {
    HWND hwnd;
    UINT message;
    std::atomic<bool> cancelled = false;

    std::mutex mutex;  // protege lo que sigue
    Status status;
    Release release;
    fs::path setup;
    wil::unique_hfile lock;  // el instalador ya comprobado: mientras esté abierto, nadie puede cambiarlo

    ~Operation() {
        lock.reset();
        std::error_code error;
        if (!setup.empty() && status.phase != Phase::Installing)
            fs::remove(setup, error);
    }

    void set(Phase phase, int percent = 0) {
        {
            const std::scoped_lock hold(mutex);
            status.phase = phase;
            status.percent = percent;
        }
        if (!cancelled)
            PostMessageW(hwnd, message, 0, 0);
    }

    void check() {
        const bool manual = status.manual;
        std::string manifest;
        if (manual || Due()) {
            // Por si falla (sin conexión), se reintentará mañana; si va bien, dentro de un mes.
            WriteNumber<uint64_t>(L"NextCheck", NowTicks() + kDay);
            try {
                const Bytes data = Get(std::wstring(kReleases) + L"/latest/download/VisorUpdate-" VISOR_ARCH ".txt", kMaxManifest,
                                       [&](size_t) { return !cancelled; });
                manifest.assign(data.begin(), data.end());
                THROW_HR_IF(NTE_BAD_SIGNATURE, !ParseManifest(manifest));
                WriteString(L"Manifest", std::wstring(manifest.begin(), manifest.end()));
                WriteNumber<uint64_t>(L"NextCheck", NowTicks() + kInterval);
            } catch (...) {
                LOG_CAUGHT_EXCEPTION();
                if (manual)
                    return set(Phase::CheckFailed);
                manifest.clear();
            }
        }
        if (manifest.empty())
            manifest = KnownManifest();
        const auto found = ParseManifest(manifest);
        if (!found || found->version <= Current()) {
            RegDeleteKeyValueW(HKEY_CURRENT_USER, kSettings, L"Manifest");  // ya instalada: no hay que volver a mirarla
            return set(Phase::UpToDate);
        }
        if (!manual && ReadString(kSettings, L"Skip") == ToString(found->version))
            return set(Phase::UpToDate);
        {
            const std::scoped_lock hold(mutex);
            release = *found;
            status.version = ToString(found->version);
        }
        set(Phase::Available);
    }

    void fetch() {
        const std::wstring version = ToString(release.version);
        int shown = 0;
        const Bytes data = Get(std::format(L"{0}/download/v{1}/VisorSetup-{1}-" VISOR_ARCH ".exe", kReleases, version),
                               size_t(release.size), [&](size_t done) {
                                   if (const int percent = int(done * 100 / release.size); percent != shown)
                                       set(Phase::Downloading, shown = percent);
                                   return !cancelled;
                               });
        THROW_HR_IF(NTE_BAD_HASH, data.size() != release.size || Sha256(data) != release.hash);

        GUID id;
        THROW_IF_FAILED(CoCreateGuid(&id));
        const fs::path path = fs::temp_directory_path() / std::format(L"VisorSetup-{}-{:08x}{:04x}{:04x}.exe", version, id.Data1, id.Data2, id.Data3);
        {
            const wil::unique_hfile file(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, nullptr));
            THROW_LAST_ERROR_IF(!file);
            setup = path;
            DWORD written = 0;
            THROW_IF_WIN32_BOOL_FALSE(WriteFile(file.get(), data.data(), DWORD(data.size()), &written, nullptr));
        }
        // Para ejecutarlo no puede estar abierto para escribir: se reabre sin dejar que otros lo cambien, y se comprueba
        // lo que hay en el disco.
        wil::unique_hfile file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
        THROW_LAST_ERROR_IF(!file);
        Bytes stored(data.size() + 1);
        DWORD read = 0;
        THROW_IF_WIN32_BOOL_FALSE(ReadFile(file.get(), stored.data(), DWORD(stored.size()), &read, nullptr));
        THROW_HR_IF(NTE_BAD_HASH, read != release.size || Sha256({stored.data(), read}) != release.hash);
        lock = std::move(file);
        set(Phase::Ready, 100);
    }
};

bool Updater::Supported() {
    static const bool supported = [] {
        if (kPublicKey.empty())
            return false;
        const fs::path installed = ReadString(kUninstallKey, L"InstallLocation");
        const fs::path own = fs::path(wil::GetModuleFileNameW<std::wstring>(nullptr)).parent_path();
        return !installed.empty() && _wcsicmp(installed.c_str(), own.c_str()) == 0;
    }();
    return supported;
}

bool Updater::Automatic() {
    return ReadNumber<DWORD>(L"Automatic", 1) != 0;
}

void Updater::SetAutomatic(bool enabled) {
    WriteNumber<DWORD>(L"Automatic", enabled);
}

const wchar_t* Updater::DownloadPage() {
    return L"" VISOR_UPDATE_URL L"/latest";
}

void Updater::start(Phase phase, bool manual) {
    auto next = std::make_shared<Operation>();
    next->hwnd = hwnd_;
    next->message = message_;
    if (operation_) {
        operation_->cancelled = true;
        const std::scoped_lock hold(operation_->mutex);
        next->status = operation_->status;
        next->release = operation_->release;
    }
    next->status.phase = phase;
    next->status.percent = 0;
    next->status.manual = manual;
    operation_ = next;
    // Suelto: al cerrar Visor no se espera a la red. Solo usa la operación, que es también suya.
    std::thread([next, phase, manual] {
        if (!manual)
            SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
        try {
            phase == Phase::Checking ? next->check() : next->fetch();
        } catch (...) {
            LOG_CAUGHT_EXCEPTION();
            next->set(phase == Phase::Checking ? Phase::CheckFailed : Phase::Failed);
        }
    }).detach();
}

void Updater::checkIfDue() {
    if (!operation_ && Supported() && Automatic() && (Due() || !ReadString(kSettings, L"Manifest").empty()))
        start(Phase::Checking, false);
}

void Updater::checkNow() {
    const Phase phase = status().phase;
    if (Supported() && phase != Phase::Checking && phase != Phase::Downloading && phase != Phase::Ready && phase != Phase::Installing)
        start(Phase::Checking, true);
    else if (phase == Phase::Checking && !status().manual)
        start(Phase::Checking, true);  // la automática no diría nada
}

void Updater::download() {
    if (status().phase == Phase::Available)
        start(Phase::Downloading, true);
}

void Updater::install(const std::wstring& image) {
    if (status().phase != Phase::Ready)
        return;
    Operation& op = *operation_;
    std::wstring command = std::format(L"\"{}\" /update /open \"{}\"", op.setup.native(), image);
    STARTUPINFOW startup{sizeof(startup)};
    wil::unique_process_information process;
    // En la carpeta temporal: si heredase la de Visor, que puede ser la de instalación, no podría cambiarla.
    if (!CreateProcessW(op.setup.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, op.setup.parent_path().c_str(), &startup,
                        &process)) {
        LOG_LAST_ERROR();  // p. ej., Control inteligente de aplicaciones
        op.set(Phase::Failed);
        return;
    }
    AllowSetForegroundWindow(process.dwProcessId);
    op.set(Phase::Installing, 100);
}

void Updater::skip() {
    WriteString(L"Skip", status().version);
    cancel();
}

void Updater::cancel() {
    if (!operation_)
        return;
    operation_->cancelled = true;
    if (status().phase != Phase::Downloading) {
        operation_.reset();
        return;
    }
    auto offer = std::make_shared<Operation>();
    offer->hwnd = hwnd_;
    offer->message = message_;
    {
        const std::scoped_lock hold(operation_->mutex);
        offer->status = operation_->status;
        offer->release = operation_->release;
    }
    offer->status.phase = Phase::Available;
    operation_ = std::move(offer);
}

Updater::Status Updater::status() const {
    if (!operation_)
        return {};
    const std::scoped_lock hold(operation_->mutex);
    return operation_->status;
}
