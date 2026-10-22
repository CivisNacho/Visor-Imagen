#include "decode/Decoder.h"

#include "decode/AvifDecoder.h"
#include "decode/GifDecoder.h"
#include "decode/JpegDecoder.h"
#include "decode/JxlImageDecoder.h"
#include "decode/PngDecoder.h"
#include "decode/WebpDecoder.h"
#include "decode/WicDecoder.h"

#include <windows.h>

std::unique_ptr<IDecoder> CreateDecoder(std::span<const uint8_t> bytes) {
    if (JpegDecoder::Probe(bytes))
        return std::make_unique<JpegDecoder>(bytes);
    if (PngDecoder::Probe(bytes))
        return std::make_unique<PngDecoder>(bytes);
    if (GifDecoder::Probe(bytes))
        return std::make_unique<GifDecoder>(bytes);
    if (WebpDecoder::Probe(bytes))
        return std::make_unique<WebpDecoder>(bytes);
    if (AvifDecoder::Probe(bytes))
        return std::make_unique<AvifDecoder>(bytes);
    if (JxlImageDecoder::Probe(bytes))
        return std::make_unique<JxlImageDecoder>(bytes);
    // Respaldo universal: TIFF, BMP, ICO, JPEG XR, DDS y los códecs instalados en el sistema.
    return WicDecoder::Create(bytes);
}

bool IsSupportedExtension(std::wstring_view extension) {
    for (const wchar_t* known : {L"jpg", L"jpeg", L"jpe", L"jfif", L"png", L"apng", L"gif", L"webp", L"avif", L"jxl", L"tif",
                                 L"tiff", L"bmp", L"dib", L"ico", L"jxr", L"wdp", L"dds"}) {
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

FrameResult SafeDecodeNextFrame(IDecoder& decoder, const DecodeTarget& target, uint32_t& delayMs,
                                const std::stop_token& stop) {
    __try {
        return decoder.decodeNextFrame(target, delayMs, stop);
    } __except (InPageFilter(GetExceptionCode())) {
        return FrameResult::Error;
    }
}
