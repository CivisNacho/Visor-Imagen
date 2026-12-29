#include "app/Resident.h"

#include <wil/resource.h>

#include <cstring>
#include <vector>

namespace {

constexpr wchar_t kResidentProperty[] = L"VisorResident";
constexpr ULONG_PTR kRequestId = 0x31525356;  // «VSR1»: cambia si cambia el formato

// Cabecera del mensaje; detrás va la ruta en UTF-16, sin terminador.
struct RequestHeader {
    FILETIME launched;
    int showCommand;
};

std::wstring ProcessPath(HANDLE process) {
    std::wstring path(32768, L'\0');
    DWORD length = DWORD(path.size());
    if (!QueryFullProcessImageNameW(process, 0, path.data(), &length))
        return {};
    path.resize(length);
    return path;
}

std::wstring FullPath(const std::wstring& file) {
    const DWORD size = GetFullPathNameW(file.c_str(), 0, nullptr, nullptr);
    std::wstring path(size, L'\0');
    const DWORD length = size ? GetFullPathNameW(file.c_str(), size, path.data(), nullptr) : 0;
    if (!length || length >= size)
        return file;
    path.resize(length);
    return path;
}

}  // namespace

HWND FindResident() {
    std::wstring self;
    for (HWND hwnd = nullptr; (hwnd = FindWindowExW(nullptr, hwnd, L"VisorWindow", nullptr));) {
        if (!GetPropW(hwnd, kResidentProperty))
            continue;
        DWORD id = 0;
        GetWindowThreadProcessId(hwnd, &id);
        const wil::unique_handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id));
        if (!process)
            continue;
        if (self.empty())
            self = ProcessPath(GetCurrentProcess());
        if (_wcsicmp(ProcessPath(process.get()).c_str(), self.c_str()) == 0)
            return hwnd;
    }
    return nullptr;
}

void MarkResident(HWND hwnd, bool resident) {
    if (resident)
        SetPropW(hwnd, kResidentProperty, HANDLE(1));
    else
        RemovePropW(hwnd, kResidentProperty);
}

bool ForwardToResident(const std::wstring& file, int showCommand) {
    const HWND resident = FindResident();
    if (!resident)
        return false;
    const std::wstring path = file.empty() ? file : FullPath(file);
    RequestHeader header{};
    header.showCommand = showCommand;
    FILETIME exit, kernel, user;
    GetProcessTimes(GetCurrentProcess(), &header.launched, &exit, &kernel, &user);
    std::vector<std::byte> message(sizeof(header) + path.size() * sizeof(wchar_t));
    std::memcpy(message.data(), &header, sizeof(header));
    std::memcpy(message.data() + sizeof(header), path.data(), path.size() * sizeof(wchar_t));
    COPYDATASTRUCT data{kRequestId, DWORD(message.size()), message.data()};

    // El Explorador da el derecho a pasar a primer plano al proceso que lanza: se cede al residente.
    DWORD id = 0;
    GetWindowThreadProcessId(resident, &id);
    AllowSetForegroundWindow(id);
    // Sin tope mientras el residente atienda mensajes: solo se desiste si Windows lo da por colgado. El plazo es
    // cada cuánto lo comprueba.
    DWORD_PTR accepted = 0;
    return SendMessageTimeoutW(resident, WM_COPYDATA, 0, LPARAM(&data), SMTO_ABORTIFHUNG | SMTO_NOTIMEOUTIFNOTHUNG,
                               1000, &accepted) &&
           accepted == TRUE;
}

std::optional<ResidentRequest> ParseResidentRequest(const COPYDATASTRUCT* data) {
    RequestHeader header;
    if (!data || data->dwData != kRequestId || !data->lpData || data->cbData < sizeof(header) ||
        (data->cbData - sizeof(header)) % sizeof(wchar_t))
        return std::nullopt;
    std::memcpy(&header, data->lpData, sizeof(header));
    ResidentRequest request;
    request.showCommand = header.showCommand;
    request.launched = header.launched;
    request.path.resize((data->cbData - sizeof(header)) / sizeof(wchar_t));
    std::memcpy(request.path.data(), static_cast<const std::byte*>(data->lpData) + sizeof(header),
                request.path.size() * sizeof(wchar_t));
    return request;
}

void SetBackgroundPriority(bool background) {
    MEMORY_PRIORITY_INFORMATION memory{background ? ULONG(MEMORY_PRIORITY_VERY_LOW) : ULONG(MEMORY_PRIORITY_NORMAL)};
    SetProcessInformation(GetCurrentProcess(), ProcessMemoryPriority, &memory, sizeof(memory));
    PROCESS_POWER_THROTTLING_STATE power{PROCESS_POWER_THROTTLING_CURRENT_VERSION};
    if (background)  // al volver, ControlMask = 0: decide Windows, como en cualquier proceso
        power.ControlMask = power.StateMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &power, sizeof(power));
}
