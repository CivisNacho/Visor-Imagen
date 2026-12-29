#include "app/Trace.h"

#ifdef VISOR_PROFILE

// El mismo GUID está en tools/Visor.wprp y tools/perfil.ps1.
// {5B0C6A52-8E0F-4C57-9D0B-3A1E7C2F6D84}
TRACELOGGING_DEFINE_PROVIDER(g_visorTrace, "Visor",
                             (0x5b0c6a52, 0x8e0f, 0x4c57, 0x9d, 0x0b, 0x3a, 0x1e, 0x7c, 0x2f, 0x6d, 0x84));

namespace trace {

Session::Session() {
    TraceLoggingRegister(g_visorTrace);
}

Session::~Session() {
    TraceLoggingUnregister(g_visorTrace);
}

}  // namespace trace

#endif
