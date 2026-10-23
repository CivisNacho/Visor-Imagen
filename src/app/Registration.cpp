#include "app/Registration.h"

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>

#include "i18n/Strings.h"

#include <string>

namespace {

constexpr wchar_t kAppName[] = L"Visor";  // nombre en RegisteredApplications (y en registeredAppUser=)
constexpr wchar_t kCapabilities[] = L"Software\\Visor\\Capabilities";
constexpr wchar_t kApplication[] = L"Software\\Classes\\Applications\\Visor.exe";

struct Format {
    const wchar_t* extension;
    i18n::S typeName;
};

// Las mismas extensiones que IsSupportedExtension (FolderModel), con el nombre que muestra el Explorador.
constexpr Format kFormats[] = {
    {L"jpg", i18n::S::TypeJpeg},   {L"jpeg", i18n::S::TypeJpeg},  {L"jpe", i18n::S::TypeJpeg},
    {L"jfif", i18n::S::TypeJpeg},  {L"png", i18n::S::TypePng},    {L"apng", i18n::S::TypeApng},
    {L"gif", i18n::S::TypeGif},    {L"webp", i18n::S::TypeWebp},  {L"avif", i18n::S::TypeAvif},
    {L"jxl", i18n::S::TypeJxl},    {L"heic", i18n::S::TypeHeic},  {L"heif", i18n::S::TypeHeif},
    {L"hif", i18n::S::TypeHeif},   {L"psd", i18n::S::TypePsd},    {L"psb", i18n::S::TypePsb},
    {L"tif", i18n::S::TypeTiff},   {L"tiff", i18n::S::TypeTiff},  {L"bmp", i18n::S::TypeBmp},
    {L"dib", i18n::S::TypeBmp},    {L"ico", i18n::S::TypeIcon},   {L"jxr", i18n::S::TypeJxr},
    {L"wdp", i18n::S::TypeJxr},    {L"dds", i18n::S::TypeDds},
};

std::wstring ExePath() {
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), DWORD(path.size())));
    return path;
}

std::wstring OpenCommand(const std::wstring& exe) {
    return L"\"" + exe + L"\" \"%1\"";
}

bool SetString(const std::wstring& key, const wchar_t* name, const std::wstring& value) {
    return RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), name, REG_SZ, value.c_str(),
                           DWORD((value.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

// Valor vacío REG_NONE: así se declaran OpenWithProgids y SupportedTypes.
bool SetEmpty(const std::wstring& key, const wchar_t* name) {
    return RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), name, REG_NONE, nullptr, 0) == ERROR_SUCCESS;
}

}  // namespace

bool RegisterFileAssociations() {
    const std::wstring exe = ExePath();
    const std::wstring command = OpenCommand(exe);
    const std::wstring icon = L"\"" + exe + L"\",0";
    const std::wstring capabilities = kCapabilities;
    const std::wstring application = kApplication;
    bool ok = true;

    ok &= SetString(capabilities, L"ApplicationName", kAppName);
    ok &= SetString(capabilities, L"ApplicationDescription", i18n::Text(i18n::S::AppDescription));
    ok &= SetString(capabilities, L"ApplicationIcon", icon);
    ok &= SetString(application, L"FriendlyAppName", kAppName);
    ok &= SetString(application + L"\\DefaultIcon", nullptr, icon);
    ok &= SetString(application + L"\\shell\\open\\command", nullptr, command);

    for (const Format& format : kFormats) {
        const std::wstring dotted = std::wstring(L".") + format.extension;
        const std::wstring progId = std::wstring(L"Visor.") + format.extension;
        const std::wstring progKey = L"Software\\Classes\\" + progId;
        ok &= SetString(progKey, nullptr, i18n::Text(format.typeName));
        ok &= SetString(progKey, L"FriendlyTypeName", i18n::Text(format.typeName));
        ok &= SetString(progKey + L"\\DefaultIcon", nullptr, icon);
        ok &= SetString(progKey + L"\\shell\\open\\command", nullptr, command);
        ok &= SetString(progKey + L"\\Application", L"ApplicationName", kAppName);
        ok &= SetEmpty(L"Software\\Classes\\" + dotted + L"\\OpenWithProgids", progId.c_str());
        ok &= SetEmpty(application + L"\\SupportedTypes", dotted.c_str());
        ok &= SetString(capabilities + L"\\FileAssociations", dotted.c_str(), progId);
    }

    // Al final: Configuración solo lista la aplicación cuando todo lo anterior ya existe.
    ok &= SetString(L"Software\\RegisteredApplications", kAppName, capabilities);
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return ok;
}

void UnregisterFileAssociations() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\RegisteredApplications", 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS) {
        RegDeleteValueW(key, kAppName);
        RegCloseKey(key);
    }
    for (const Format& format : kFormats) {
        const std::wstring progId = std::wstring(L"Visor.") + format.extension;
        RegDeleteTreeW(HKEY_CURRENT_USER, (L"Software\\Classes\\" + progId).c_str());
        const std::wstring openWith = std::wstring(L"Software\\Classes\\.") + format.extension + L"\\OpenWithProgids";
        RegDeleteKeyValueW(HKEY_CURRENT_USER, openWith.c_str(), progId.c_str());
    }
    RegDeleteTreeW(HKEY_CURRENT_USER, kApplication);
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Visor");
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
}

void RefreshFileAssociations() {
    // Una lectura de registro (microsegundos): solo se reescribe si Visor ya estaba registrado.
    wchar_t current[32768];
    DWORD size = sizeof(current);
    const std::wstring key = std::wstring(kApplication) + L"\\shell\\open\\command";
    if (RegGetValueW(HKEY_CURRENT_USER, key.c_str(), nullptr, RRF_RT_REG_SZ, nullptr, current, &size) != ERROR_SUCCESS)
        return;
    // Solo si el exe registrado ya no existe: otra copia (p. ej. la build Debug) no se apropia del registro.
    std::wstring registered = current;
    registered = registered.substr(1, registered.find(L'"', 1) - 1);
    if (GetFileAttributesW(registered.c_str()) == INVALID_FILE_ATTRIBUTES)
        RegisterFileAssociations();
}

void OpenDefaultAppsSettings() {
    // Windows 11 abre directamente la página de Visor; si no la reconoce, la lista general.
    const std::wstring page = std::wstring(L"ms-settings:defaultapps?registeredAppUser=") + kAppName;
    if (reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", page.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
        ShellExecuteW(nullptr, L"open", L"ms-settings:defaultapps", nullptr, nullptr, SW_SHOWNORMAL);
}
