#include "pipeline/ImageCache.h"

ImageCache::Entry* ImageCache::find(const std::wstring& path) {
    const auto it = entries_.find(path);
    if (it == entries_.end())
        return nullptr;
    it->second.lastUse = ++clock_;
    return &it->second;
}

std::shared_ptr<GpuImage> ImageCache::full(const std::wstring& path) {
    const Entry* entry = find(path);
    return entry ? entry->full : nullptr;
}

std::shared_ptr<GpuImage> ImageCache::preview(const std::wstring& path) {
    const Entry* entry = find(path);
    return entry ? entry->preview : nullptr;
}

void ImageCache::put(const std::wstring& path, bool isPreview, std::shared_ptr<GpuImage> image) {
    Entry& entry = entries_[path];
    if (isPreview && entry.full)  // ya llegó la completa: la vista previa sobra
        return;
    used_ -= entry.bytes();
    if (isPreview) {
        entry.preview = std::move(image);
    } else {
        entry.full = std::move(image);
        entry.preview = nullptr;
    }
    entry.lastUse = ++clock_;
    used_ += entry.bytes();
    evict();
}

void ImageCache::setProtected(std::vector<std::wstring> paths) {
    protected_ = {std::make_move_iterator(paths.begin()), std::make_move_iterator(paths.end())};
    evict();
}

uint64_t ImageCache::releaseUnprotected() {
    const uint64_t before = used_;
    std::erase_if(entries_, [&](const auto& entry) {
        if (protected_.contains(entry.first))
            return false;
        used_ -= entry.second.bytes();
        return true;
    });
    return before - used_;
}

void ImageCache::keepOnly(std::vector<std::wstring> paths) {
    setProtected(std::move(paths));
    releaseUnprotected();
}

void ImageCache::remove(const std::wstring& path) {
    const auto it = entries_.find(path);
    if (it == entries_.end())
        return;
    used_ -= it->second.bytes();
    entries_.erase(it);
}

void ImageCache::removeIf(const std::function<bool(const GpuImage&)>& predicate) {
    std::erase_if(entries_, [&](const auto& entry) {
        const Entry& e = entry.second;
        if (!(e.full && predicate(*e.full)) && !(e.preview && predicate(*e.preview)))
            return false;
        used_ -= e.bytes();
        return true;
    });
}

void ImageCache::clear() {
    entries_.clear();
    used_ = 0;
}

void ImageCache::evict() {
    while (used_ > budget_) {
        auto victim = entries_.end();
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if (!protected_.contains(it->first) && (victim == entries_.end() || it->second.lastUse < victim->second.lastUse))
                victim = it;
        }
        if (victim == entries_.end())
            return;
        used_ -= victim->second.bytes();
        entries_.erase(victim);
    }
}
