#pragma once

// Registro de Visor como aplicación de imágenes en HKCU (sin permisos de administrador): ProgID por
// formato, Capabilities y RegisteredApplications. Windows no deja que una aplicación se ponga como
// predeterminada por su cuenta; tras registrarse se abre Configuración > Aplicaciones predeterminadas.

// Registra los formatos admitidos con la ruta actual de Visor.exe. Devuelve false si falla.
bool RegisterFileAssociations();

// Borra todo lo escrito por RegisterFileAssociations.
void UnregisterFileAssociations();

// Si Visor está registrado pero ese exe ya no existe (se movió), lo registra con la ruta actual.
void RefreshFileAssociations();

// Abre la página de Visor en Configuración > Aplicaciones > Aplicaciones predeterminadas.
void OpenDefaultAppsSettings();
