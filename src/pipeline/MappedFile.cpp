#include "pipeline/MappedFile.h"

MappedFile::~MappedFile() {
    close();
}

void MappedFile::close() {
    if (view_)
        UnmapViewOfFile(view_);
    view_ = nullptr;
    size_ = 0;
    mapping_.reset();
    file_.reset();
}

bool MappedFile::open(const std::wstring& path) {
    file_.reset(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    return file_ && map();
}

bool MappedFile::open(HANDLE file) {
    file_.reset(file);
    return file_ && map();
}

bool MappedFile::map() {
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file_.get(), &size) || size.QuadPart <= 0)
        return false;

    mapping_.reset(CreateFileMappingW(file_.get(), nullptr, PAGE_READONLY, 0, 0, nullptr));
    if (!mapping_)
        return false;

    view_ = static_cast<const uint8_t*>(MapViewOfFile(mapping_.get(), FILE_MAP_READ, 0, 0, 0));
    if (!view_)
        return false;
    size_ = size_t(size.QuadPart);
    return true;
}
