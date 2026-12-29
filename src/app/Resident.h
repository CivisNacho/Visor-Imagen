#pragma once

#include <windows.h>

#include <optional>
#include <string>

// Visor residente (--resident): un proceso oculto con la ventana, el dispositivo gráfico y los shaders ya creados.
// Al abrir una imagen, el Visor que lanza el Explorador le pasa la ruta y termina; al cerrar la ventana, el
// residente vuelve a ocultarse. Si está ocupado con otra imagen, la nueva se abre en su propio proceso, como siempre.
struct ResidentRequest {
    std::wstring path;     // absoluta; vacía: abrir sin imagen
    int showCommand = SW_SHOWNORMAL;
    FILETIME launched{};   // creación del proceso que la envía (para medir)
};

// Ventana del residente que ejecuta este mismo Visor.exe (otra copia o versión no cuenta); nullptr si no hay.
HWND FindResident();
// Marca la ventana como residente (o deja de hacerlo).
void MarkResident(HWND hwnd, bool resident);

// Pasa la imagen al residente. false si no hay, está ocupado o no responde: se abre en este proceso.
bool ForwardToResident(const std::wstring& file, int showCommand);
// Petición recibida con WM_COPYDATA; vacío si no lo es.
std::optional<ResidentRequest> ParseResidentRequest(const COPYDATASTRUCT* data);

// En segundo plano: las páginas de este proceso son las primeras que Windows retira si falta RAM, y lo poco que
// ejecute va a los núcleos y frecuencias de menor consumo (EcoQoS). Al volver, lo normal.
void SetBackgroundPriority(bool background);
