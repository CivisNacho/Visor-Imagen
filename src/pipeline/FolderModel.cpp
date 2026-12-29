#include "pipeline/FolderModel.h"

#include "app/Trace.h"
#include "decode/Decoder.h"

#include <shlwapi.h>
#include <wil/resource.h>

#include <algorithm>
#include <cwctype>
#include <utility>

namespace {

std::wstring LowerExtension(const std::wstring& name) {
    const size_t dot = name.find_last_of(L'.');
    std::wstring ext = dot == std::wstring::npos ? std::wstring() : name.substr(dot + 1);
    for (auto& c : ext)
        c = wchar_t(std::towlower(c));
    return ext;
}

bool IsIsolatedExtension(const std::wstring& ext) {
    return ext == L"psd" || ext == L"psb" || ext == L"heic" || ext == L"heif" || ext == L"hif" ||
           ext == L"svg" || ext == L"svgz";
}

bool SameName(const std::wstring& a, const std::wstring& b) {
    return a.size() == b.size() && _wcsicmp(a.c_str(), b.c_str()) == 0;
}

// Nombres de las imágenes de la carpeta, en el orden del sistema de archivos.
std::vector<std::wstring> ReadNames(const std::wstring& directory, const std::stop_token& stop) {
    std::vector<std::wstring> names;
    WIN32_FIND_DATAW data;
    wil::unique_hfind find(FindFirstFileExW((directory + L"\\*").c_str(), FindExInfoBasic, &data,
                                            FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH));
    if (!find)
        return names;
    do {
        if (data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))
            continue;
        if (IsSupportedExtension(LowerExtension(data.cFileName)))
            names.emplace_back(data.cFileName);
    } while (!stop.stop_requested() && FindNextFileW(find.get(), &data));
    return names;
}

}  // namespace

void FolderModel::close() {
    watcher_ = {};  // el vigilante se detiene y se une
    latest_.reset();
    listed_ = hasIsolated_ = false;
    files_ = {};
    index_ = 0;
}

void FolderModel::open(const std::wstring& filePath, HWND notify, UINT message) {
    close();

    wchar_t full[MAX_PATH * 8];
    const DWORD length = GetFullPathNameW(filePath.c_str(), DWORD(std::size(full)), full, nullptr);
    const std::wstring path = length && length < std::size(full) ? std::wstring(full, length) : filePath;
    const size_t slash = path.find_last_of(L"\\/");
    const std::wstring directory = slash == std::wstring::npos ? L"." : path.substr(0, slash);
    const std::wstring name = slash == std::wstring::npos ? path : path.substr(slash + 1);
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
        files_.push_back(directory + L"\\" + name);
    watcher_ = std::jthread(
        [this, directory, name, notify, message](std::stop_token stop) { watch(stop, directory, name, notify, message); });
}

void FolderModel::watch(const std::stop_token& stop, const std::wstring& directory, const std::wstring& opened,
                        HWND notify, UINT message) {
    wil::unique_event stopEvent(wil::EventOptions::ManualReset);
    std::stop_callback onStop(stop, [&] { stopEvent.SetEvent(); });
    // Antes de listar: lo que cambie mientras se lee la carpeta queda señalado y se vuelve a listar.
    wil::unique_hfind_change change(
        FindFirstChangeNotificationW(directory.c_str(), FALSE,
                                     FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE));
    std::vector<std::wstring> previous, sorted;
    for (;;) {
        {
            VISOR_TRACE_SCOPE("FolderList");
            auto names = ReadNames(directory, stop);
            // El archivo abierto se incluye aunque su extensión no esté en la lista (mostrará su error).
            if (!opened.empty() && std::ranges::none_of(names, [&](const auto& n) { return SameName(n, opened); }) &&
                GetFileAttributesW((directory + L"\\" + opened).c_str()) != INVALID_FILE_ATTRIBUTES)
                names.push_back(opened);
            if (stop.stop_requested())
                return;
            if (names != previous) {  // si solo cambió el contenido de un archivo, el orden es el mismo
                sorted = names;
                std::ranges::sort(sorted, [](const auto& a, const auto& b) { return StrCmpLogicalW(a.c_str(), b.c_str()) < 0; });
                previous = std::move(names);
            }
            Listing listing;
            listing.files.reserve(sorted.size());
            for (const auto& name : sorted) {
                listing.files.push_back(directory + L"\\" + name);
                listing.hasIsolated = listing.hasIsolated || IsIsolatedExtension(LowerExtension(name));
            }
            std::unique_lock lock(mutex_);
            const bool notified = latest_.has_value();  // la ventana aún no ha recogido la anterior: basta un aviso
            latest_ = std::move(listing);
            lock.unlock();
            if (!notified)
                PostMessageW(notify, message, 0, 0);
        }
        if (!change)
            return;
        const HANDLE handles[] = {stopEvent.get(), change.get()};
        if (WaitForMultipleObjects(2, handles, FALSE, INFINITE) != WAIT_OBJECT_0 + 1 ||
            !FindNextChangeNotification(change.get()))
            return;
    }
}

bool FolderModel::update() {
    std::optional<Listing> listing;
    {
        std::lock_guard lock(mutex_);
        listing.swap(latest_);
    }
    if (!listing)
        return false;
    const std::wstring keep = files_.empty() ? std::wstring() : current();
    files_ = std::move(listing->files);
    hasIsolated_ = listing->hasIsolated;
    listed_ = true;
    index_ = std::min(index_, files_.empty() ? 0 : files_.size() - 1);
    auto found = std::ranges::find(files_, keep);
    if (found == files_.end() && !keep.empty())  // abierta con otras mayúsculas: se conserva la ruta ya en uso
        found = std::ranges::find_if(files_, [&](const auto& file) { return SameName(file, keep); });
    if (found != files_.end()) {
        index_ = size_t(found - files_.begin());
        *found = keep;
    }
    return true;
}

void FolderModel::removeCurrent() {
    if (files_.empty())
        return;
    files_.erase(files_.begin() + ptrdiff_t(index_));
    index_ = std::min(index_, files_.empty() ? 0 : files_.size() - 1);
}
