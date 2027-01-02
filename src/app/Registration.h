#pragma once

// Registro de Visor como aplicación de imágenes en HKCU (sin permisos de administrador): ProgID por
// formato, Capabilities y RegisteredApplications. Windows no deja que una aplicación se ponga como
// predeterminada por su cuenta; tras registrarse se abre Configuración > Aplicaciones predeterminadas.

// Registra los formatos admitidos con la ruta actual de Visor.exe. Devuelve false si falla.
bool RegisterFileAssociations();

// Borra todo lo escrito por RegisterFileAssociations.
void UnregisterFileAssociations();

// Inicio con Windows (HKCU, clave Run): `Visor.exe --resident` al iniciar sesión, o deja de hacerlo. También se
// puede desactivar en Configuración > Aplicaciones > Inicio o en el Administrador de tareas; si está desactivado
// allí, esa decisión se respeta y se abre la página para cambiarla. Devuelve false si falla.
bool SetStartWithWindows(bool enabled);

// Si Visor está registrado (formatos o inicio con Windows) pero ese exe ya no existe, lo registra con la ruta actual.
void RefreshFileAssociations();
// Tras actualizar: si Visor está registrado, vuelve a registrarlo, por si la versión nueva abre más formatos.
bool UpdateFileAssociations();

// Abre la página de Visor en Configuración > Aplicaciones > Aplicaciones predeterminadas.
void OpenDefaultAppsSettings();
