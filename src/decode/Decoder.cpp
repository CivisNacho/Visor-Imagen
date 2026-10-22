#include "decode/Decoder.h"

#include "decode/JpegDecoder.h"
#include "decode/PngDecoder.h"

#include <windows.h>

std::unique_ptr<IDecoder> CreateDecoder(std::span<const uint8_t> bytes) {
    if (JpegDecoder::Probe(bytes))
        return std::make_unique<JpegDecoder>(bytes);
    if (PngDecoder::Probe(bytes))
        return std::make_unique<PngDecoder>(bytes);
    return nullptr;
}

bool IsSupportedExtension(std::wstring_view extension) {
    for (const wchar_t* known : {L"jpg", L"jpeg", L"jpe", L"jfif", L"png"}) {
        if (extension == known)
            return true;
    }
    return false;
}

namespace {
int InPageFilter(DWORD code) {
    return code == EXCEPTION_IN_PAGE_ERROR ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH;
}
}  // namespace

bool SafeReadInfo(IDecoder& decoder, ImageInfo& info) {
    __try {
        return decoder.readInfo(info);
    } __except (InPageFilter(GetExceptionCode())) {
        return false;
    }
}

bool SafeDecode(IDecoder& decoder, const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) {
    __try {
        return decoder.decode(target, denominator, stop);
    } __except (InPageFilter(GetExceptionCode())) {
        return false;
    }
}
