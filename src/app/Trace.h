#pragma once

// Marcadores ETW (TraceLogging) de las fases del visor, para perfilar con WPR/WPA (tools/perfil.ps1).
// Solo existen en la compilación de perfilado (preset x64-profile, VISOR_PROFILE): en las demás no generan código.
//
//   VISOR_TRACE_SCOPE("Fase", campos...)  evento de inicio aquí y de fin al salir del ámbito, en el mismo hilo
//   VISOR_TRACE_MARK("Suceso", campos...) evento puntual
//
// Nombres de más de cuatro letras: sin campos, tracerpt no descodifica los más cortos.
// Los campos son los de TraceLogging: TraceLoggingWideString(texto, "nombre"), TraceLoggingUInt32(n, "nombre")...
// Con VISOR_PROFILE desactivado sus expresiones no se evalúan: no pueden tener efectos.

#ifdef VISOR_PROFILE

#include <windows.h>

#include <TraceLoggingProvider.h>
#include <winmeta.h>

#include <wil/resource.h>

TRACELOGGING_DECLARE_PROVIDER(g_visorTrace);

namespace trace {
// Registra el proveedor mientras vive; los eventos anteriores o posteriores se descartan.
struct Session {
    Session();
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
};
}  // namespace trace

#define VISOR_TRACE_JOIN2(a, b) a##b
#define VISOR_TRACE_JOIN(a, b) VISOR_TRACE_JOIN2(a, b)

#define VISOR_TRACE_SESSION() const trace::Session visorTraceSession
#define VISOR_TRACE_MARK(name, ...) TraceLoggingWrite(g_visorTrace, name, __VA_ARGS__)
#define VISOR_TRACE_SCOPE(name, ...)                                                              \
    TraceLoggingWrite(g_visorTrace, name, TraceLoggingOpcode(WINEVENT_OPCODE_START), __VA_ARGS__); \
    const auto VISOR_TRACE_JOIN(visorTraceScope, __LINE__) = wil::scope_exit(                     \
        [] { TraceLoggingWrite(g_visorTrace, name, TraceLoggingOpcode(WINEVENT_OPCODE_STOP)); })

#else

#define VISOR_TRACE_SESSION() ((void)0)
#define VISOR_TRACE_MARK(name, ...) ((void)0)
#define VISOR_TRACE_SCOPE(name, ...) ((void)0)

#endif
