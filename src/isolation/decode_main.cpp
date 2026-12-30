// VisorDecode.exe: proceso aislado (integridad baja, sin win32k, dentro de un job) que ejecuta
// los decodificadores de mayor riesgo. Atiende peticiones por el pipe que recibe en --pipe.
// No abre rutas: el archivo y la memoria de salida llegan como handles duplicados por el visor.
#include "app/Trace.h"
#include "decode/HeifDecoder.h"
#include "decode/PsdDecoder.h"
#include "decode/SvgDecoder.h"
#include "decode/TiffDecoder.h"
#include "isolation/Protocol.h"
#include "pipeline/MappedFile.h"

#include <lunasvg.h>
#include <windows.h>

#include <cstring>
#include <cwchar>
#include <memory>

namespace {

bool PipeTransfer(HANDLE pipe, void* data, DWORD size, bool write) {
    auto* p = static_cast<uint8_t*>(data);
    while (size > 0) {
        DWORD done = 0;
        if (!(write ? WriteFile(pipe, p, size, &done, nullptr) : ReadFile(pipe, p, size, &done, nullptr)) || done == 0)
            return false;
        p += done;
        size -= done;
    }
    return true;
}

// Qué archivo es y cuándo se escribió.
struct FileVersion {
    bool known = false;
    FILE_ID_INFO id{};
    int64_t written = 0, size = 0;
    bool operator==(const FileVersion& other) const {
        return known == other.known && written == other.written && size == other.size &&
               std::memcmp(&id, &other.id, sizeof(id)) == 0;
    }
};

FileVersion VersionOf(HANDLE file) {
    FileVersion version;
    FILE_BASIC_INFO basic{};
    LARGE_INTEGER size{};
    version.known = GetFileInformationByHandleEx(file, FileIdInfo, &version.id, sizeof(version.id)) &&
                    GetFileInformationByHandleEx(file, FileBasicInfo, &basic, sizeof(basic)) && GetFileSizeEx(file, &size);
    version.written = basic.LastWriteTime.QuadPart;
    version.size = size.QuadPart;
    return version;
}

struct Session {
    MappedFile file;
    std::unique_ptr<IDecoder> decoder;
    HostFormat format = HostFormat::Unknown;
    FileVersion version;
    HostReply reply;
    bool dark = false;
};

// `previous`: la sesión anterior. Un SVG se vuelve a abrir por cada zona que se dibuja al ampliarlo: si es el mismo, se
// sigue con el documento ya leído.
std::unique_ptr<Session> Open(HANDLE file, bool dark, std::unique_ptr<Session> previous, HostReply& reply) {
    VISOR_TRACE_SCOPE("HostOpen");
    const FileVersion version = VersionOf(file);
    if (previous && previous->format == HostFormat::Svg && version.known && previous->version == version &&
        (previous->dark == dark || !previous->reply.themed)) {
        CloseHandle(file);
        reply = previous->reply;
        return previous;
    }
    previous.reset();
    auto session = std::make_unique<Session>();
    session->version = version;
    session->dark = dark;
    if (!session->file.open(file))
        return nullptr;
    const auto bytes = session->file.bytes();
    PsdDecoder* psd = nullptr;
    if (PsdDecoder::Probe(bytes)) {
        auto decoder = std::make_unique<PsdDecoder>(bytes);
        psd = decoder.get();
        session->decoder = std::move(decoder);
    } else if (TiffDecoder::Probe(bytes)) {
        session->decoder = std::make_unique<TiffDecoder>(bytes);
        session->format = HostFormat::Tiff;
    } else if (SvgDecoder::Probe(bytes)) {
        session->decoder = std::make_unique<SvgDecoder>(bytes, dark);
        session->format = HostFormat::Svg;
    } else {
        session->decoder = std::make_unique<HeifDecoder>(bytes);
        session->format = HostFormat::Heic;
    }
    ImageInfo info;
    if (!SafeReadInfo(*session->decoder, info))
        return nullptr;
    if (psd)
        session->format = psd->usesThumbnail() ? HostFormat::PsdThumbnail : psd->isPsb() ? HostFormat::Psb : HostFormat::Psd;
    reply.ok = 1;
    reply.width = info.width;
    reply.height = info.height;
    reply.maxScaleDenominator = session->decoder->maxScaleDenominator();
    reply.format = session->format;
    reply.hasAlpha = info.hasAlpha;
    reply.orientation = info.orientation;
    reply.hdr = info.hdr;
    reply.hdrOutput = session->decoder->supportsHdrOutput();
    reply.peakNits = info.peakNits;
    reply.vector = info.vector;
    reply.animated = info.animated;
    reply.paperOnDark = info.paperOnDark;
    reply.paperOnLight = info.paperOnLight;
    reply.themed = info.themed;
    session->reply = reply;
    if (session->format == HostFormat::Svg)
        session->file.close();  // ya está leído entero: el programa que lo edita puede volver a guardarlo
    return session;
}

bool Decode(Session& session, const HostRequest& request, std::vector<VectorRegion::Click> clicks) {
    VISOR_TRACE_SCOPE("HostDecode", TraceLoggingUInt32(request.denominator, "denominator"));
    wil::unique_handle section(reinterpret_cast<HANDLE>(request.handle));
    auto* view = static_cast<uint8_t*>(MapViewOfFile(section.get(), FILE_MAP_WRITE, 0, 0, 0));
    if (!view)
        return false;
    DecodeTarget target{view, request.pitch};
    target.format = request.pixelFormat == uint32_t(PixelFormat::Rgba16F) && session.decoder->supportsHdrOutput()
                        ? PixelFormat::Rgba16F
                        : PixelFormat::Bgra8;
    const bool ok = request.op == HostOp::Region
                        ? SafeDecodeRegion(*session.decoder, target,
                                           {request.x, request.y, request.scaleX, request.scaleY, request.width, request.height, request.time,
                                            std::move(clicks)},
                                           std::stop_token{})
                        : SafeDecode(*session.decoder, target, request.denominator, std::stop_token{});
    UnmapViewOfFile(view);
    return ok;
}

// Imagen WebP o AVIF que hay dentro de un SVG: la decodifica el visor (Protocol.h).
lunasvg::Bitmap BorrowImage(void* pipe, const char* data, size_t length) {
    HostReply ask;
    ask.imageBytes = length;
    HostRequest request;
    const auto receive = [&](DWORD access) -> uint8_t* {
        if (!PipeTransfer(pipe, &request, sizeof(request), false) || request.magic != kHostMagic || !request.handle)
            return nullptr;
        const wil::unique_handle section(reinterpret_cast<HANDLE>(request.handle));
        return static_cast<uint8_t*>(MapViewOfFile(section.get(), access, 0, 0, 0));
    };
    if (!PipeTransfer(pipe, &ask, sizeof(ask), true))
        return {};
    const wil::unique_mapview_ptr<uint8_t> encoded(receive(FILE_MAP_WRITE));
    if (!request.handle)
        return {};
    HostReply done;
    done.ok = encoded != nullptr;
    if (encoded)
        std::memcpy(encoded.get(), data, length);
    if (!PipeTransfer(pipe, &done, sizeof(done), true))
        return {};
    const wil::unique_mapview_ptr<uint8_t> pixels(receive(FILE_MAP_READ));
    if (!pixels)
        return {};

    const uint32_t width = request.width, height = request.height, turn = request.orientation;
    const bool swap = turn >= 5, flipX = turn == 2 || turn == 3 || turn == 7 || turn == 8, flipY = turn == 3 || turn == 4 || turn == 6 || turn == 7;
    lunasvg::Bitmap bitmap(int(swap ? height : width), int(swap ? width : height));
    if (bitmap.isNull())
        return {};
    const auto* source = reinterpret_cast<const uint32_t*>(pixels.get());
    for (uint32_t y = 0; y < uint32_t(bitmap.height()); ++y) {
        auto* row = reinterpret_cast<uint32_t*>(bitmap.data() + size_t(y) * bitmap.stride());
        for (uint32_t x = 0; x < uint32_t(bitmap.width()); ++x) {
            const uint32_t sx = swap ? y : x, sy = swap ? x : y;
            row[x] = source[size_t(flipY ? height - 1 - sy : sy) * width + (flipX ? width - 1 - sx : sx)];
        }
    }
    return bitmap;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR commandLine, int) {
    VISOR_TRACE_SESSION();
    VISOR_TRACE_MARK("HostMain");
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    // Sin CommandLineToArgvW: shell32 arrastra user32, y win32k está deshabilitado en este proceso.
    const wchar_t* argument = std::wcsstr(commandLine, L"--pipe ");
    if (!argument)
        return 2;
    const HANDLE pipe = reinterpret_cast<HANDLE>(uintptr_t(std::wcstoull(argument + 7, nullptr, 10)));

    lunasvg::setImageLoader(BorrowImage, pipe);

    std::unique_ptr<Session> session;
    for (;;) {
        HostRequest request;
        if (!PipeTransfer(pipe, &request, sizeof(request), false) || request.magic != kHostMagic)
            return 0;  // el visor cerró el pipe
        std::vector<VectorRegion::Click> clicks(request.clicks);
        if (!PipeTransfer(pipe, clicks.data(), DWORD(clicks.size() * sizeof(clicks[0])), false))
            return 0;
        HostReply reply;
        if (request.op == HostOp::Open) {
            session = Open(reinterpret_cast<HANDLE>(request.handle), request.dark, std::move(session), reply);
        } else if ((request.op == HostOp::Decode || request.op == HostOp::Region) && session) {
            reply.ok = Decode(*session, request, std::move(clicks));
            reply.animated = session->decoder->keepsMoving();
        } else if (request.handle) {
            CloseHandle(reinterpret_cast<HANDLE>(request.handle));
        }
        if (!PipeTransfer(pipe, &reply, sizeof(reply), true))
            return 0;
    }
}
