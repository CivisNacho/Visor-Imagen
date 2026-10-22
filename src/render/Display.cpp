#include "render/Display.h"

#include <dxgi1_6.h>
#include <wil/com.h>
#include <wil/resource.h>

#include <algorithm>
#include <cwchar>

namespace {

// Camino activo de QueryDisplayConfig que corresponde al dispositivo GDI del monitor (\\.\DISPLAY1…).
bool FindPath(const wchar_t* device, DISPLAYCONFIG_PATH_INFO& found) {
    UINT32 pathCount = 0, modeCount = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS)
        return false;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) !=
        ERROR_SUCCESS)
        return false;
    for (UINT32 i = 0; i < pathCount; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = paths[i].sourceInfo.adapterId;
        source.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source.header) == ERROR_SUCCESS && std::wcscmp(source.viewGdiDeviceName, device) == 0) {
            found = paths[i];
            return true;
        }
    }
    return false;
}

// Pico de luminancia que declara la pantalla (DXGI). 0 si no se encuentra.
float MaxLuminance(HMONITOR monitor) {
    // Fábrica nueva en cada consulta: la de la app guarda la configuración de salidas de cuando se creó.
    wil::com_ptr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put()))))
        return 0;
    wil::com_ptr<IDXGIAdapter1> adapter;
    for (UINT a = 0; factory->EnumAdapters1(a, adapter.put()) != DXGI_ERROR_NOT_FOUND; ++a) {
        wil::com_ptr<IDXGIOutput> output;
        for (UINT o = 0; adapter->EnumOutputs(o, output.put()) != DXGI_ERROR_NOT_FOUND; ++o) {
            auto output6 = output.try_query<IDXGIOutput6>();
            DXGI_OUTPUT_DESC1 desc{};
            if (output6 && SUCCEEDED(output6->GetDesc1(&desc)) && desc.Monitor == monitor)
                return desc.MaxLuminance;
        }
    }
    return 0;
}

std::vector<uint8_t> MonitorProfile(const wchar_t* device) {
    std::vector<uint8_t> bytes;
    const wil::unique_hdc dc(CreateDCW(L"DISPLAY", device, nullptr, nullptr));
    if (!dc)
        return bytes;
    wchar_t path[MAX_PATH] = {};
    DWORD size = MAX_PATH;
    if (!GetICMProfileW(dc.get(), &size, path))
        return bytes;
    const wil::unique_hfile file(CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
    LARGE_INTEGER length{};
    if (!file || !GetFileSizeEx(file.get(), &length) || length.QuadPart <= 128 || length.QuadPart > (4 << 20))
        return bytes;
    bytes.resize(size_t(length.QuadPart));
    DWORD read = 0;
    if (!ReadFile(file.get(), bytes.data(), DWORD(bytes.size()), &read, nullptr) || read != bytes.size())
        bytes.clear();
    return bytes;
}

}  // namespace

DisplayInfo QueryDisplay(HMONITOR monitor) {
    DisplayInfo info;
    info.monitor = monitor;
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!monitor || !GetMonitorInfoW(monitor, &mi))
        return info;

    DISPLAYCONFIG_PATH_INFO path{};
    if (FindPath(mi.szDevice, path)) {
        DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO color{};
        color.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
        color.header.size = sizeof(color);
        color.header.adapterId = path.targetInfo.adapterId;
        color.header.id = path.targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&color.header) == ERROR_SUCCESS && color.advancedColorEnabled) {
            // Con «gestión automática del color» en SDR también se activa el color avanzado, pero
            // con la gama amplia forzada: la salida sigue siendo SDR.
            info.osManaged = true;
            info.hdr = !color.wideColorEnforced;
        }
        if (info.hdr) {
            DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
            white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
            white.header.size = sizeof(white);
            white.header.adapterId = path.targetInfo.adapterId;
            white.header.id = path.targetInfo.id;
            if (DisplayConfigGetDeviceInfo(&white.header) == ERROR_SUCCESS && white.SDRWhiteLevel > 0)
                info.sdrWhiteNits = float(white.SDRWhiteLevel) / 1000.0f * 80.0f;
        }
    }
    if (info.hdr) {
        const float peak = MaxLuminance(monitor);
        // Algunas pantallas declaran valores absurdos (0, o por debajo del blanco SDR).
        info.maxNits = peak > info.sdrWhiteNits ? peak : std::max(1000.0f, info.sdrWhiteNits);
    } else if (!info.osManaged) {
        info.icc = MonitorProfile(mi.szDevice);
    }
    return info;
}
