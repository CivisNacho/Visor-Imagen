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

bool SafeDecode(IDecoder& decoder, const DecodeTarget& target, const std::stop_token& stop) {
    __try {
        return decoder.decode(target, stop);
    } __except (InPageFilter(GetExceptionCode())) {
        return false;
    }
}
