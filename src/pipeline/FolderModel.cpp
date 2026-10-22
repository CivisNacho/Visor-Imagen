#include "pipeline/FolderModel.h"

#include "decode/Decoder.h"

#include <shlwapi.h>
#include <wil/resource.h>

#include <algorithm>
#include <cwctype>

namespace {

std::wstring LowerExtension(const std::wstring& name) {
    const size_t dot = name.find_last_of(L'.');
    std::wstring ext = dot == std::wstring::npos ? std::wstring() : name.substr(dot + 1);
    for (auto& c : ext)
        c = wchar_t(std::towlower(c));
    return ext;
}

}  // namespace

void FolderModel::open(const std::wstring& filePath, HWND notify, UINT message) {
    wchar_t full[MAX_PATH * 8];
    const DWORD length = GetFullPathNameW(filePath.c_str(), DWORD(std::size(full)), full, nullptr);
    const std::wstring path = length && length < std::size(full) ? std::wstring(full, length) : filePath;
    const size_t slash = path.find_last_of(L"\\/");
    directory_ = slash == std::wstring::npos ? L"." : path.substr(0, slash);
    scan(path);

    // Cambia de carpeta: el vigilante anterior se detiene y se une.
    watcher_ = std::jthread([directory = directory_, notify, message](std::stop_token stop) {
        wil::unique_hfind_change change(
            FindFirstChangeNotificationW(directory.c_str(), FALSE,
                                         FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE));
        if (!change)
            return;
        wil::unique_event stopEvent(wil::EventOptions::ManualReset);
        std::stop_callback onStop(stop, [&] { stopEvent.SetEvent(); });
        const HANDLE handles[] = {change.get(), stopEvent.get()};
        while (WaitForMultipleObjects(2, handles, FALSE, INFINITE) == WAIT_OBJECT_0) {
            // Agrupa ráfagas (copias de muchos archivos) en un solo aviso.
            if (stopEvent.wait(150))
                return;
            PostMessageW(notify, message, 0, 0);
            if (!FindNextChangeNotification(change.get()))
                return;
        }
    });
}

void FolderModel::rescan() {
    if (directory_.empty())
        return;
    scan(files_.empty() ? std::wstring() : current());
}

void FolderModel::scan(const std::wstring& keep) {
    const size_t previousIndex = index_;
    std::vector<std::wstring> names;
    WIN32_FIND_DATAW data;
    wil::unique_hfind find(FindFirstFileExW((directory_ + L"\\*").c_str(), FindExInfoBasic, &data,
                                            FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH));
    if (find) {
        do {
            if (data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))
                continue;
            if (IsSupportedExtension(LowerExtension(data.cFileName)))
                names.emplace_back(data.cFileName);
        } while (FindNextFileW(find.get(), &data));
    }

    // El archivo abierto se incluye aunque su extensión no esté en la lista (mostrará su error).
    const size_t slash = keep.find_last_of(L"\\/");
    const std::wstring keepName = slash == std::wstring::npos ? keep : keep.substr(slash + 1);
    if (!keepName.empty() && GetFileAttributesW(keep.c_str()) != INVALID_FILE_ATTRIBUTES &&
        std::ranges::none_of(names, [&](const std::wstring& n) { return _wcsicmp(n.c_str(), keepName.c_str()) == 0; }))
        names.push_back(keepName);

    std::ranges::sort(names, [](const std::wstring& a, const std::wstring& b) { return StrCmpLogicalW(a.c_str(), b.c_str()) < 0; });

    files_.clear();
    files_.reserve(names.size());
    index_ = std::min(previousIndex, names.empty() ? 0 : names.size() - 1);
    for (const auto& name : names) {
        if (_wcsicmp(name.c_str(), keepName.c_str()) == 0)
            index_ = files_.size();
        files_.push_back(directory_ + L"\\" + name);
    }
}
