#include "app/App.h"

#include <shellapi.h>
#include <wil/result.h>

#include <string>
#include <vector>

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand) {
    auto com = wil::CoInitializeEx(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> args;
    for (int i = 1; i < argc; ++i)
        args.emplace_back(argv[i]);
    LocalFree(argv);

    try {
        App app;
        return app.run(instance, showCommand, args);
    } catch (const std::exception& e) {
        MessageBoxA(nullptr, e.what(), "Visor: error fatal", MB_ICONERROR);
        return 1;
    }
}
