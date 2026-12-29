// VisorDecode.exe: proceso aislado (integridad baja, sin win32k, dentro de un job) que ejecuta
// los decodificadores de mayor riesgo. Atiende peticiones por el pipe que recibe en --pipe.
// No abre rutas: el archivo y la memoria de salida llegan como handles duplicados por el visor.
#include "app/Trace.h"
#include "decode/HeifDecoder.h"
#include "decode/PsdDecoder.h"
#include "decode/TiffDecoder.h"
#include "isolation/Protocol.h"
#include "pipeline/MappedFile.h"

#include <windows.h>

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

struct Session {
    MappedFile file;
    std::unique_ptr<IDecoder> decoder;
    HostFormat format = HostFormat::Unknown;
};

std::unique_ptr<Session> Open(HANDLE file, HostReply& reply) {
    VISOR_TRACE_SCOPE("HostOpen");
    auto session = std::make_unique<Session>();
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
    return session;
}

bool Decode(Session& session, const HostRequest& request) {
    VISOR_TRACE_SCOPE("HostDecode", TraceLoggingUInt32(request.denominator, "denominator"));
    wil::unique_handle section(reinterpret_cast<HANDLE>(request.handle));
    auto* view = static_cast<uint8_t*>(MapViewOfFile(section.get(), FILE_MAP_WRITE, 0, 0, 0));
    if (!view)
        return false;
    DecodeTarget target{view, request.pitch};
    target.format = request.pixelFormat == uint32_t(PixelFormat::Rgba16F) && session.decoder->supportsHdrOutput()
                        ? PixelFormat::Rgba16F
                        : PixelFormat::Bgra8;
    const bool ok = SafeDecode(*session.decoder, target, request.denominator, std::stop_token{});
    UnmapViewOfFile(view);
    return ok;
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

    std::unique_ptr<Session> session;
    for (;;) {
        HostRequest request;
        if (!PipeTransfer(pipe, &request, sizeof(request), false) || request.magic != kHostMagic)
            return 0;  // el visor cerró el pipe
        HostReply reply;
        if (request.op == HostOp::Open) {
            session.reset();
            session = Open(reinterpret_cast<HANDLE>(request.handle), reply);
        } else if (request.op == HostOp::Decode && session) {
            reply.ok = Decode(*session, request);
        } else if (request.handle) {
            CloseHandle(reinterpret_cast<HANDLE>(request.handle));
        }
        if (!PipeTransfer(pipe, &reply, sizeof(reply), true))
            return 0;
    }
}
