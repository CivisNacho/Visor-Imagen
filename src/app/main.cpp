#include "app/App.h"
#include "app/Registration.h"
#include "app/Resident.h"
#include "app/Trace.h"
#include "i18n/Strings.h"

#include <appmodel.h>
#include <shellapi.h>
#include <wil/result.h>

#include <algorithm>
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
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> args;
    for (int i = 1; i < argc; ++i)
        args.emplace_back(argv[i]);
    LocalFree(argv);

    // Con un Visor residente libre, la imagen la muestra él (antes de cargar nada más en este proceso).
    if (args.empty() || (args.size() == 1 && !args[0].starts_with(L"--"))) {
        if (ForwardToResident(args.empty() ? std::wstring() : args[0], showCommand))
            return 0;
    }
    if (args.size() == 1 && args[0] == L"--resident-exit") {
        if (const HWND resident = FindResident())
            PostMessageW(resident, App::kResidentExitMessage, 0, 0);
        return 0;
    }
    if (std::ranges::find(args, L"--resident") != args.end() && FindResident())
        return 0;  // ya hay uno

    auto com = wil::CoInitializeEx(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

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
    if (args.size() == 1 && args[0] == L"--update-registration")  // lo llama el instalador al actualizar
        return IsPackaged() || UpdateFileAssociations() ? 0 : 1;
    if (args.size() == 1 && args[0] == L"--unregister") {
        if (!IsPackaged()) {
            UnregisterFileAssociations();
            SetStartWithWindows(false);
        }
        return 0;
    }
    // Inicio con Windows: el residente queda listo al iniciar sesión, y ya mismo: este proceso pasa a serlo. Al
    // desactivarlo, el que haya termina.
    if (args.size() == 2 && args[0] == L"--startup" && (args[1] == L"on" || args[1] == L"off")) {
        if (IsPackaged() || !SetStartWithWindows(args[1] == L"on")) {
            MessageBoxW(nullptr, i18n::Text(i18n::S::StartupFailed), L"Visor", MB_ICONERROR);
            return 1;
        }
        const HWND resident = FindResident();
        if (args[1] == L"off") {
            if (resident)
                PostMessageW(resident, App::kResidentExitMessage, 0, 0);
            return 0;
        }
        if (resident)
            return 0;
        args = {L"--resident"};
    }
    if (!IsPackaged())
        RefreshFileAssociations();

    try {
        App app;
        return app.run(instance, showCommand, args);
    } catch (const std::exception& e) {
        if (args.size() == 1 && args[0] == L"--resident")
            return 1;  // arranca solo, con Windows: sin él, cada imagen se abre en su propio proceso
        const std::string what = e.what();
        const int length = MultiByteToWideChar(CP_ACP, 0, what.c_str(), -1, nullptr, 0);
        std::wstring message(length > 0 ? size_t(length - 1) : 0, L'\0');
        if (length > 0)
            MultiByteToWideChar(CP_ACP, 0, what.c_str(), -1, message.data(), length);
        MessageBoxW(nullptr, message.c_str(), i18n::Text(i18n::S::FatalTitle), MB_ICONERROR);
        return 1;
    }
}
