// Envoltorios SEH de los decodificadores, compartidos por Visor y VisorDecode.
#include "decode/Decoder.h"

#include <windows.h>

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

bool SafeDecodeRegion(IDecoder& decoder, const DecodeTarget& target, const VectorRegion& region, const std::stop_token& stop) {
    __try {
        return decoder.decodeRegion(target, region, stop);
    } __except (InPageFilter(GetExceptionCode())) {
        return false;
    }
}

bool SafeDecodeEmbeddedPreview(IDecoder& decoder, const DecodeTarget& target, const std::stop_token& stop) {
    __try {
        return decoder.decodeEmbeddedPreview(target, stop);
    } __except (InPageFilter(GetExceptionCode())) {
        return false;
    }
}

FrameResult SafeDecodeNextFrame(IDecoder& decoder, const DecodeTarget& target, uint32_t& delayMs,
                                const std::stop_token& stop) {
    __try {
        return decoder.decodeNextFrame(target, delayMs, stop);
    } __except (InPageFilter(GetExceptionCode())) {
        return FrameResult::Error;
    }
}
