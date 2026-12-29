#include "app/App.h"
#include "app/Registration.h"
#include "app/Trace.h"
#include "i18n/Strings.h"

#include <appmodel.h>
#include <shellapi.h>
#include <wil/result.h>

#include <string>
#include <vector>

// Instalado como MSIX: las asociaciones las declara el manifiesto y el registro de HKCU está virtualizado.
static bool IsPackaged() {
    UINT32 length = 0;
    return GetCurrentPackageFullName(&length, nullptr) == ERROR_INSUFFICIENT_BUFFER;
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand) {
    VISOR_TRACE_SESSION();
    VISOR_TRACE_MARK("ProcessMain");
    auto com = wil::CoInitializeEx(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> args;
    for (int i = 1; i < argc; ++i)
        args.emplace_back(argv[i]);
    LocalFree(argv);

    // --lang es|en|fr|de|it|pt: idioma de la interfaz (por defecto, el de Windows). Se quita de los argumentos.
    std::wstring language;
    for (size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] == L"--lang") {
            language = args[i + 1];
            args.erase(args.begin() + i, args.begin() + i + 2);
            break;
        }
    }
    i18n::Init(language);

    // Asociaciones de archivos: se registran (o se quitan) y el proceso termina sin abrir ventana.
    if (args.size() == 1 && args[0] == L"--register") {
        if (!IsPackaged() && !RegisterFileAssociations()) {
            MessageBoxW(nullptr, i18n::Text(i18n::S::RegisterFailed), L"Visor", MB_ICONERROR);
            return 1;
        }
        OpenDefaultAppsSettings();
        return 0;
    }
    if (args.size() == 1 && args[0] == L"--unregister") {
        if (!IsPackaged())
            UnregisterFileAssociations();
        return 0;
    }
    if (!IsPackaged())
        RefreshFileAssociations();

    try {
        App app;
        return app.run(instance, showCommand, args);
    } catch (const std::exception& e) {
        const std::string what = e.what();
        const int length = MultiByteToWideChar(CP_ACP, 0, what.c_str(), -1, nullptr, 0);
        std::wstring message(length > 0 ? size_t(length - 1) : 0, L'\0');
        if (length > 0)
            MultiByteToWideChar(CP_ACP, 0, what.c_str(), -1, message.data(), length);
        MessageBoxW(nullptr, message.c_str(), i18n::Text(i18n::S::FatalTitle), MB_ICONERROR);
        return 1;
    }
}
