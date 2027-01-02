// Instalador y desinstalador de Visor, para el usuario actual y sin permisos de administrador. Es el mismo código en
// dos ejecutables: VisorSetup.exe lleva dentro los archivos (payload.cab) e instala; VisorUninstall.exe, que va entre
// esos archivos, no los lleva y desinstala.
//
//   VisorSetup.exe [/silent [/default] [/background]]
//   VisorSetup.exe /update [/open <imagen>]: lo ejecuta Visor para actualizarse (src/update)
//   VisorUninstall.exe [/silent]
//   /lang es|en|fr|de|it|pt|zh-Hant|zh-Hans|ja|hi: idioma de las ventanas (por defecto, el de Windows)
//
// Los formatos y el inicio con Windows los registra el propio Visor.exe (--register, --startup).
#include "i18n/Strings.h"
#include "setup/resource.h"

#include <windows.h>
#include <commctrl.h>
#include <setupapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <wil/com.h>
#include <wil/resource.h>
#include <wil/result.h>
#include <wil/stl.h>
#include <wil/win32_helpers.h>

#include <algorithm>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using i18n::S;

namespace {

constexpr wchar_t kUninstallKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\" VISOR_NAME;
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunApprovedKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
constexpr UINT kResidentExitMessage = WM_APP + 5;  // App::kResidentExitMessage
constexpr UINT WM_FINISHED = WM_APP + 1;

struct Options {
    bool makeDefault = true;
    bool background = false;
};

fs::path KnownFolder(REFKNOWNFOLDERID id) {
    wil::unique_cotaskmem_string path;
    THROW_IF_FAILED(SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, path.put()));
    return path.get();
}

// Siempre la misma carpeta: reinstalar actualiza la copia que hay, nunca deja dos.
fs::path InstallFolder() {
    return KnownFolder(FOLDERID_UserProgramFiles) / L"" VISOR_NAME;
}

fs::path ShortcutPath() {
    return KnownFolder(FOLDERID_Programs) / L"" VISOR_NAME L".lnk";
}

fs::path OwnPath() {
    return wil::GetModuleFileNameW<std::wstring>(nullptr);
}

bool ValueExists(const wchar_t* key, const wchar_t* name) {
    return RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_ANY, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}

// En una reinstalación, las casillas empiezan como está ahora.
Options CurrentOptions() {
    if (!ValueExists(kUninstallKey, L"DisplayName"))
        return {};
    return {ValueExists(L"Software\\RegisteredApplications", L"" VISOR_NAME), ValueExists(kRunKey, L"" VISOR_NAME)};
}

// Ejecuta el Visor instalado con `arguments`. Con `wait`, hasta que termina; lanza si no devuelve 0.
void RunVisor(const fs::path& folder, const wchar_t* arguments, bool wait) {
    const fs::path exe = folder / L"Visor.exe";
    std::wstring command = L"\"" + exe.native() + L"\" " + arguments;
    STARTUPINFOW startup{sizeof(startup)};
    wil::unique_process_information process;
    THROW_IF_WIN32_BOOL_FALSE(CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, folder.c_str(),
                                             &startup, &process));
    if (!wait)
        return;
    AllowSetForegroundWindow(process.dwProcessId);  // --register abre Configuración
    THROW_LAST_ERROR_IF(WaitForSingleObject(process.hProcess, INFINITE) == WAIT_FAILED);
    DWORD code = 0;
    THROW_IF_WIN32_BOOL_FALSE(GetExitCodeProcess(process.hProcess, &code));
    THROW_HR_IF(E_FAIL, code != 0);
}

// Cierra los Visor abiertos desde esa carpeta, también el residente, y espera a que terminen. Un visor no tiene nada
// sin guardar. Solo se fuerza el cierre de los que Windows da por colgados.
void CloseRunning(const fs::path& folder) {
    struct Running {
        DWORD id;
        wil::unique_handle process;
    };
    std::vector<Running> running;
    const wil::unique_tool_help_snapshot snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    THROW_LAST_ERROR_IF(!snapshot);
    PROCESSENTRY32W entry{sizeof(entry)};
    for (BOOL more = Process32FirstW(snapshot.get(), &entry); more; more = Process32NextW(snapshot.get(), &entry)) {
        if (_wcsicmp(entry.szExeFile, L"Visor.exe") != 0 && _wcsicmp(entry.szExeFile, L"VisorDecode.exe") != 0)
            continue;
        wil::unique_handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE, FALSE,
                                               entry.th32ProcessID));
        std::wstring path(32768, L'\0');
        DWORD length = DWORD(path.size());
        if (!process || !QueryFullProcessImageNameW(process.get(), 0, path.data(), &length))
            continue;
        path.resize(length);
        std::error_code error;
        if (fs::equivalent(fs::path(path).parent_path(), folder, error))
            running.push_back({entry.th32ProcessID, std::move(process)});
    }
    for (HWND hwnd = nullptr; (hwnd = FindWindowExW(nullptr, hwnd, L"VisorWindow", nullptr));) {
        DWORD id = 0;
        GetWindowThreadProcessId(hwnd, &id);
        const auto owner = std::ranges::find(running, id, &Running::id);
        if (owner == running.end())
            continue;
        // El residente deja de serlo (y, si está oculto, termina); con una imagen a la vista, lo cierra WM_CLOSE.
        PostMessageW(hwnd, kResidentExitMessage, 0, 0);
        DWORD_PTR result = 0;
        if (!SendMessageTimeoutW(hwnd, WM_CLOSE, 0, 0, SMTO_ABORTIFHUNG | SMTO_NOTIMEOUTIFNOTHUNG, 1000, &result) &&
            IsHungAppWindow(hwnd))
            TerminateProcess(owner->process.get(), 1);
        hwnd = nullptr;  // la lista de ventanas ha cambiado: se empieza de nuevo
        THROW_LAST_ERROR_IF(WaitForSingleObject(owner->process.get(), INFINITE) == WAIT_FAILED);
        running.erase(owner);
    }
    // Los que quedan no tienen ventana: los procesos aislados terminan con su Visor.
    for (const Running& r : running)
        THROW_LAST_ERROR_IF(WaitForSingleObject(r.process.get(), INFINITE) == WAIT_FAILED);
}

UINT CALLBACK OnCabinet(void* context, UINT notification, UINT_PTR parameter, UINT_PTR) {
    const auto& folder = *static_cast<const fs::path*>(context);
    if (notification == SPFILENOTIFY_FILEINCABINET) {
        auto& file = *reinterpret_cast<FILE_IN_CABINET_INFO_W*>(parameter);
        const std::wstring target = (folder / fs::path(file.NameInCabinet).filename()).native();
        if (target.size() >= std::size(file.FullTargetName)) {
            file.Win32Error = ERROR_FILENAME_EXCED_RANGE;
            return FILEOP_ABORT;
        }
        wcscpy_s(file.FullTargetName, target.c_str());
        return FILEOP_DOIT;
    }
    if (notification == SPFILENOTIFY_FILEEXTRACTED)
        return reinterpret_cast<const FILEPATHS_W*>(parameter)->Win32Error;
    return NO_ERROR;
}

void Extract(const fs::path& folder) {
    const HRSRC resource = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_PAYLOAD), RT_RCDATA);
    THROW_LAST_ERROR_IF_NULL(resource);
    const void* data = LockResource(LoadResource(nullptr, resource));
    const DWORD size = SizeofResource(nullptr, resource);
    const fs::path cabinet = folder / L"payload.cab";
    {
        const wil::unique_hfile file(CreateFileW(cabinet.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr));
        THROW_LAST_ERROR_IF(!file);
        DWORD written = 0;
        THROW_IF_WIN32_BOOL_FALSE(WriteFile(file.get(), data, size, &written, nullptr));
    }
    THROW_IF_WIN32_BOOL_FALSE(
        SetupIterateCabinetW(cabinet.c_str(), 0, reinterpret_cast<PSP_FILE_CALLBACK_W>(OnCabinet), const_cast<fs::path*>(&folder)));
    fs::remove(cabinet);
}

void CreateShortcut(const fs::path& exe) {
    const auto link = wil::CoCreateInstance<IShellLinkW>(CLSID_ShellLink);
    THROW_IF_FAILED(link->SetPath(exe.c_str()));
    THROW_IF_FAILED(link->SetWorkingDirectory(exe.parent_path().c_str()));
    THROW_IF_FAILED(link->SetDescription(i18n::Text(S::AppDescription)));
    THROW_IF_FAILED(link.query<IPersistFile>()->Save(ShortcutPath().c_str(), TRUE));
}

// La entrada de Configuración > Aplicaciones > Aplicaciones instaladas.
void WriteUninstallEntry(const fs::path& folder) {
    const auto set = [](const wchar_t* name, const std::wstring& value) {
        THROW_IF_WIN32_ERROR(RegSetKeyValueW(HKEY_CURRENT_USER, kUninstallKey, name, REG_SZ, value.c_str(),
                                             DWORD((value.size() + 1) * sizeof(wchar_t))));
    };
    const auto setNumber = [](const wchar_t* name, DWORD value) {
        THROW_IF_WIN32_ERROR(RegSetKeyValueW(HKEY_CURRENT_USER, kUninstallKey, name, REG_DWORD, &value, sizeof(value)));
    };
    uint64_t bytes = 0;
    for (const auto& file : fs::directory_iterator(folder))
        bytes += file.file_size();
    const std::wstring uninstaller = L"\"" + (folder / L"VisorUninstall.exe").native() + L"\"";
    set(L"DisplayName", L"" VISOR_NAME);
    set(L"DisplayVersion", L"" VISOR_VERSION);
    set(L"DisplayIcon", (folder / L"Visor.exe").native());
    set(L"Publisher", L"Nacho García Gómez");
    set(L"InstallLocation", folder.native());
    set(L"UninstallString", uninstaller);
    set(L"QuietUninstallString", uninstaller + L" /silent");
    setNumber(L"EstimatedSize", DWORD(bytes / 1024));
    setNumber(L"NoModify", 1);
    setNumber(L"NoRepair", 1);
}

// Cambia la copia instalada por la que lleva este ejecutable. `closed` pasa a true en cuanto cierra los Visor abiertos.
void ReplaceFiles(bool& closed) {
    const fs::path folder = InstallFolder();
    const fs::path fresh = folder.native() + L".new", old = folder.native() + L".old";
    fs::remove_all(fresh);
    fs::remove_all(old);
    fs::create_directories(fresh);
    auto discard = wil::scope_exit([&] {
        std::error_code error;
        fs::remove_all(fresh, error);
    });
    Extract(fresh);

    // La carpeta se cambia entera, y si algo falla vuelve la que había: nunca queda a medias.
    closed = true;
    CloseRunning(folder);
    const bool update = fs::exists(folder);
    if (update)
        fs::rename(folder, old);
    auto restore = wil::scope_exit([&] {
        std::error_code error;
        if (update)
            fs::rename(old, folder, error);
    });
    fs::rename(fresh, folder);
    restore.release();
    discard.release();

    CreateShortcut(folder / L"Visor.exe");
    WriteUninstallEntry(folder);
    std::error_code error;
    fs::remove_all(old, error);
}

void Install(const Options& options) {
    bool closed = false;
    ReplaceFiles(closed);
    const fs::path folder = InstallFolder();
    RunVisor(folder, options.makeDefault ? L"--register" : L"--unregister", true);
    if (options.background)
        RunVisor(folder, L"--startup on", false);  // ese proceso se queda en segundo plano
    else
        RunVisor(folder, L"--startup off", true);
}

// El usuario puede tener desactivado el inicio de Visor en el Administrador de tareas: bit 0 del primer byte.
bool StartsWithWindows() {
    BYTE approved[12]{};
    DWORD size = sizeof(approved);
    return ValueExists(kRunKey, L"" VISOR_NAME) &&
           !(RegGetValueW(HKEY_CURRENT_USER, kRunApprovedKey, L"" VISOR_NAME, RRF_RT_REG_BINARY, nullptr, approved, &size) ==
                 ERROR_SUCCESS &&
             (approved[0] & 1));
}

// Borra este ejecutable, que ya no está en la carpeta de Visor, mientras aún se ejecuta: el archivo desaparece al
// terminar. Si Windows no lo permite, queda en la carpeta temporal, que Windows limpia solo.
void DeleteSelf(const fs::path& self) {
    const auto open = [&] {
        return wil::unique_hfile(CreateFileW(self.c_str(), DELETE | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                             OPEN_EXISTING, 0, nullptr));
    };
    {
        // Mientras se ejecuta no se puede borrar su contenido, pero sí apartarlo a otra secuencia del archivo.
        const wil::unique_hfile file = open();
        constexpr wchar_t kStream[] = L":x";
        alignas(FILE_RENAME_INFO) std::byte buffer[sizeof(FILE_RENAME_INFO) + sizeof(kStream)]{};
        auto& rename = *reinterpret_cast<FILE_RENAME_INFO*>(buffer);
        rename.FileNameLength = sizeof(kStream) - sizeof(wchar_t);
        std::copy_n(kStream, std::size(kStream), rename.FileName);
        if (!file || !SetFileInformationByHandle(file.get(), FileRenameInfo, &rename, sizeof(buffer)))
            return;
    }
    const wil::unique_hfile file = open();
    FILE_DISPOSITION_INFO_EX disposition{FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS};
    if (file)
        SetFileInformationByHandle(file.get(), FileDispositionInfoEx, &disposition, sizeof(disposition));
}

std::wstring ErrorText(HRESULT hr);

// Actualización pedida desde Visor: sin preguntas y sin cambiar nada de lo configurado. Al terminar, bien o mal, vuelve
// a abrir la imagen que se estaba viendo (`open`; vacía: Visor sin imagen; nullptr: no abre nada).
int Update(const wchar_t* open) noexcept {
    std::wstring error;
    bool closed = false;
    try {
        const auto com = wil::CoInitializeEx(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        ReplaceFiles(closed);
        RunVisor(InstallFolder(), L"--update-registration", true);
    } catch (...) {
        error = ErrorText(wil::ResultFromCaughtException());
    }
    if (closed) {
        try {
            const fs::path folder = InstallFolder();
            if (open)
                RunVisor(folder, *open ? (L"\"" + std::wstring(open) + L"\"").c_str() : L"", false);
            if (StartsWithWindows())
                RunVisor(folder, L"--resident", false);
        }
        CATCH_LOG();
    }
    if (!error.empty())
        MessageBoxW(nullptr, (std::wstring(i18n::Text(S::UpdateFailed)) + L"\n\n" + error).c_str(), L"Visor",
                    MB_ICONERROR | MB_SETFOREGROUND);
    DeleteSelf(OwnPath());  // Visor lo descargó en la carpeta temporal solo para esto
    return error.empty() ? 0 : 1;
}

void Uninstall() {
    const fs::path folder = InstallFolder();
    CloseRunning(folder);
    if (fs::exists(folder / L"Visor.exe"))
        RunVisor(folder, L"--unregister", true);  // formatos e inicio con Windows
    RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunApprovedKey, L"" VISOR_NAME);
    fs::remove(ShortcutPath());

    // Este ejecutable está en esa carpeta: en marcha no se puede borrar, pero sí moverlo.
    const fs::path self = OwnPath();
    std::error_code error;
    if (fs::equivalent(self.parent_path(), folder, error)) {
        const fs::path temporary = fs::temp_directory_path() / (L"VisorUninstall-" + std::to_wstring(GetCurrentProcessId()) + L".exe");
        SetCurrentDirectoryW(temporary.parent_path().c_str());
        fs::rename(self, temporary);
        DeleteSelf(temporary);
    }
    fs::remove_all(folder);
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\" VISOR_NAME);  // ajustes de las actualizaciones
    RegDeleteTreeW(HKEY_CURRENT_USER, kUninstallKey);  // al final: si algo falla, se puede repetir
}

std::wstring ErrorText(HRESULT hr) {
    wil::unique_hlocal_string text;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, DWORD(hr), 0,
                   reinterpret_cast<wchar_t*>(text.put()), 0, nullptr);
    wchar_t code[16];
    swprintf_s(code, L"0x%08X", unsigned(hr));
    return (text ? std::wstring(text.get()) + L"\n" : std::wstring()) + code;
}

// Hace el trabajo. Texto del error, o vacío si todo ha ido bien.
std::wstring Work(bool install, const Options& options) noexcept {
    try {
        const auto com = wil::CoInitializeEx(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        install ? Install(options) : Uninstall();
        return {};
    } catch (...) {
        return ErrorText(wil::ResultFromCaughtException());
    }
}

class SetupDialog {
public:
    explicit SetupDialog(bool install) : install_(install) {}

    int show(HINSTANCE instance) {
        return int(DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_SETUP), nullptr, Procedure, LPARAM(this)));
    }

private:
    enum class Page { Ask, Working, Done, Failed };

    static INT_PTR CALLBACK Procedure(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_INITDIALOG) {
            SetWindowLongPtrW(hwnd, DWLP_USER, lp);
            reinterpret_cast<SetupDialog*>(lp)->hwnd_ = hwnd;
        }
        auto* self = reinterpret_cast<SetupDialog*>(GetWindowLongPtrW(hwnd, DWLP_USER));
        return self ? self->handle(msg, wp, lp) : FALSE;
    }

    INT_PTR handle(UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
        case WM_INITDIALOG: {
            const HICON icon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP));
            SendMessageW(hwnd_, WM_SETICON, ICON_BIG, LPARAM(icon));
            SendMessageW(hwnd_, WM_SETICON, ICON_SMALL, LPARAM(icon));
            setTitleFont();
            const Options options = CurrentOptions();
            CheckDlgButton(hwnd_, IDC_DEFAULT, options.makeDefault);
            CheckDlgButton(hwnd_, IDC_BACKGROUND, options.background);
            text(IDC_DEFAULT, S::SetupDefault);
            text(IDC_DEFAULT_NOTE, S::SetupDefaultNote);
            text(IDC_BACKGROUND, S::SetupBackground);
            text(IDC_BACKGROUND_NOTE, S::SetupBackgroundNote);
            SetWindowTextW(hwnd_, i18n::Text(install_ ? S::SetupTitle : S::UninstallTitle));
            show(Page::Ask);
            return TRUE;
        }
        case WM_DPICHANGED:
            PostMessageW(hwnd_, WM_THEMECHANGED, 0, 0);
            return FALSE;  // el tamaño lo ajusta el propio diálogo; la letra del título, después
        case WM_THEMECHANGED:
            setTitleFont();
            return FALSE;
        case WM_CTLCOLORDLG:
        case WM_CTLCOLORSTATIC: {
            const HDC dc = HDC(wp);
            const int id = GetDlgCtrlID(HWND(lp));
            SetTextColor(dc, GetSysColor(id == IDC_DEFAULT_NOTE || id == IDC_BACKGROUND_NOTE ? COLOR_GRAYTEXT : COLOR_WINDOWTEXT));
            SetBkColor(dc, GetSysColor(COLOR_WINDOW));
            return INT_PTR(GetSysColorBrush(COLOR_WINDOW));
        }
        case WM_COMMAND:
            if (LOWORD(wp) == IDOK)
                accept();
            else if (LOWORD(wp) == IDCANCEL && page_ != Page::Working)
                EndDialog(hwnd_, page_ == Page::Done ? 0 : 1);
            return TRUE;
        case WM_FINISHED:
            worker_.join();
            show(error_.empty() ? Page::Done : Page::Failed);
            return TRUE;
        }
        return FALSE;
    }

    void accept() {
        if (page_ == Page::Done) {
            try {
                RunVisor(InstallFolder(), L"", false);
            }
            CATCH_LOG();
            EndDialog(hwnd_, 0);
        } else if (page_ != Page::Working) {
            options_ = {IsDlgButtonChecked(hwnd_, IDC_DEFAULT) == BST_CHECKED,
                        IsDlgButtonChecked(hwnd_, IDC_BACKGROUND) == BST_CHECKED};
            show(Page::Working);
            worker_ = std::jthread([this] {
                error_ = Work(install_, options_);
                PostMessageW(hwnd_, WM_FINISHED, 0, 0);
            });
        }
    }

    void show(Page page) {
        page_ = page;
        const bool ask = page == Page::Ask, working = page == Page::Working;
        for (const int id : {IDC_DEFAULT, IDC_DEFAULT_NOTE, IDC_BACKGROUND, IDC_BACKGROUND_NOTE})
            visible(id, install_ && ask);
        visible(IDC_MESSAGE, !(install_ && ask));
        visible(IDC_PROGRESS, working);
        SendDlgItemMessageW(hwnd_, IDC_PROGRESS, PBM_SETMARQUEE, working, 0);
        EnableWindow(GetDlgItem(hwnd_, IDCANCEL), !working);
        EnableWindow(GetDlgItem(hwnd_, IDOK), !working);
        EnableMenuItem(GetSystemMenu(hwnd_, FALSE), SC_CLOSE, MF_BYCOMMAND | (working ? MF_GRAYED : MF_ENABLED));
        visible(IDOK, install_ || page != Page::Done);

        text(IDOK, install_ ? (page == Page::Done ? S::SetupOpen : S::SetupInstall) : S::UninstallButton);
        text(IDCANCEL, page == Page::Done || page == Page::Failed ? S::SetupClose : S::SetupCancel);
        std::wstring message;
        switch (page) {
        case Page::Ask:
            text(IDC_TITLE, install_ ? S::SetupTitle : S::UninstallTitle);
            message = i18n::Text(S::UninstallMessage);
            break;
        case Page::Working:
            text(IDC_TITLE, install_ ? S::SetupInstalling : S::UninstallWorking);
            break;
        case Page::Done:
            text(IDC_TITLE, install_ ? S::SetupDone : S::UninstallDone);
            if (install_ && options_.makeDefault)
                message = std::wstring(i18n::Text(S::SetupDoneDefault)) + L"\n\n";
            if (install_)
                message += i18n::Text(S::SetupDoneMessage);
            SetFocus(GetDlgItem(hwnd_, install_ ? IDOK : IDCANCEL));
            break;
        case Page::Failed:
            text(IDC_TITLE, S::SetupFailed);
            message = error_;
            break;
        }
        SetDlgItemTextW(hwnd_, IDC_MESSAGE, message.c_str());
    }

    void setTitleFont() {
        LOGFONTW font{};
        GetObjectW(HFONT(SendMessageW(hwnd_, WM_GETFONT, 0, 0)), sizeof(font), &font);
        font.lfHeight = font.lfHeight * 3 / 2;
        font.lfWeight = FW_SEMIBOLD;
        wil::unique_hfont title(CreateFontIndirectW(&font));
        SendDlgItemMessageW(hwnd_, IDC_TITLE, WM_SETFONT, WPARAM(title.get()), TRUE);
        titleFont_ = std::move(title);
    }
    void text(int id, S string) { SetDlgItemTextW(hwnd_, id, i18n::Text(string)); }
    void visible(int id, bool show) { ShowWindow(GetDlgItem(hwnd_, id), show ? SW_SHOW : SW_HIDE); }

    const bool install_;
    HWND hwnd_ = nullptr;
    Page page_ = Page::Ask;
    Options options_;
    std::wstring error_;
    wil::unique_hfont titleFont_;
    std::jthread worker_;
};

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);  // nunca una DLL que haya junto al instalador (Descargas)
    int argc = 0;
    const wil::unique_hlocal_ptr<wchar_t*[]> argv(CommandLineToArgvW(GetCommandLineW(), &argc));
    const auto has = [&](const wchar_t* option) {
        return std::any_of(argv.get() + 1, argv.get() + argc, [&](const wchar_t* a) { return _wcsicmp(a, option) == 0; });
    };
    std::wstring language;  // por defecto, el de Windows
    for (int i = 1; i + 1 < argc; ++i)
        if (_wcsicmp(argv[i], L"/lang") == 0)
            language = argv[i + 1];
    i18n::Init(language);
    const bool install = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_PAYLOAD), RT_RCDATA) != nullptr;
    if (install && has(L"/update")) {
        const wchar_t* open = nullptr;
        for (int i = 1; i + 1 < argc; ++i)
            if (_wcsicmp(argv[i], L"/open") == 0)
                open = argv[i + 1];
        return Update(open);
    }
    if (has(L"/silent"))
        return Work(install, {has(L"/default"), has(L"/background")}).empty() ? 0 : 1;
    const INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&controls);
    return SetupDialog(install).show(instance);
}
