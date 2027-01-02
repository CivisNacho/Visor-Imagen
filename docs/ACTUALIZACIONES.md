# Actualizaciones

Visor se actualiza desde las [releases de GitHub](https://github.com/CivisNacho/Visor-Imagen/releases), sin ningún otro
servidor. Este documento explica cómo publicar una versión, cómo funciona por dentro y cómo probarlo.

- [Publicar una versión](#publicar-una-versión)
- [La clave de firma](#la-clave-de-firma)
- [Qué ve el usuario](#qué-ve-el-usuario)
- [Cómo funciona](#cómo-funciona)
- [Seguridad](#seguridad)
- [Probarlo en local](#probarlo-en-local)

## Publicar una versión

1. Sube `VISOR_VERSION` en `CMakeLists.txt`: tres números, `1.2.0`. Solo se ofrece una versión mayor que la instalada.
2. Haz commit y push.
3. Genera los archivos, en el PC que tiene la clave privada:

   ```powershell
   .\packaging\make-setup.ps1
   ```

   En `build\setup` quedan `VisorSetup-1.2.0-x64.exe` y `VisorUpdate-x64.txt`. Si el script avisa de que no hay clave, el
   segundo no se ha creado y esa versión no llegará a las copias instaladas.
4. Crea la release con la etiqueta `v1.2.0` y adjunta **los dos archivos sin cambiarles el nombre**. Súbelos con la release
   en borrador y publícala cuando estén ambos.
5. Comprueba que figura como *Latest*. Los borradores y las *pre-releases* no le llegan a nadie, así que sirven para betas.

| Si… | Pasa esto |
|---|---|
| Falta `VisorUpdate-x64.txt` | No se ofrece. Visor lo reintenta pasado un día |
| La etiqueta no es `v` + versión, o el instalador tiene otro nombre | Se ofrece, pero la descarga falla y Visor propone ir a la página de la release |
| Se recompila el instalador sin subir también su `VisorUpdate` | La descarga se rechaza: no coincide con lo firmado |

**Si una versión sale mal,** publica otra con un número mayor: Visor nunca instala una anterior. Mientras tanto, borra la
release defectuosa o sus archivos. Marcarla como *pre-release* no basta, porque las copias que ya la conocían todavía
pueden descargarla.

La 1.1.1 y las anteriores no llevan actualizador: desde ellas hay que instalar a mano una vez.

## La clave de firma

| | Dónde está | Quién la tiene |
|---|---|---|
| Privada | `%USERPROFILE%\.visor\update-key.pem` | Solo quien publica. **Nunca va al repositorio** |
| Pública | `packaging/update-key.pub` | Todos: se compila dentro de Visor |

La crea, una sola vez, `packaging\make-update-key.ps1`, que se niega a sustituir una que ya exista. La privada no está
cifrada: guarda una copia fuera del PC, en un sitio seguro. En otro PC basta con ponerla en la misma ruta.

Sin `update-key.pub`, Visor se compila igual, pero no busca actualizaciones. Quien publique su propia versión del programa
debe usar su clave y cambiar `VISOR_UPDATE_URL`.

- **Si se pierde,** las copias instaladas no aceptarán más actualizaciones: habrá que crear otra y pedir que se instale a
  mano la siguiente versión.
- **Si la consigue alguien,** no le basta: necesita además poder publicar en el repositorio. Aun así, hay que cambiarla.
- **Para cambiarla,** publica una versión de transición que lleve dentro la pública nueva, pero firmada con la antigua:

  ```powershell
  .\packaging\sign-update.ps1 -Setup build\setup\VisorSetup-1.3.0-x64.exe -Version 1.3.0 -Arch x64 -Key antigua.pem -PublicKey antigua.pub
  ```

  Las siguientes se firman ya con la nueva. Quien se salte la de transición tendrá que instalar a mano, así que conviene
  dejarla como *Latest* una buena temporada.

## Qué ve el usuario

- Como mucho una vez cada 30 días, con la imagen ya en pantalla, Visor consulta si hay una versión nueva. Si no la hay, o
  no hay conexión, no dice nada.
- Si la hay, aparece un aviso sobre la imagen. «Actualizar» la descarga, la instala y vuelve a abrir la imagen. El aspa
  omite esa versión. Si no elige nada, el aviso vuelve al abrir Visor otra vez. En pantalla completa no se muestra.
- En la ayuda (`F1`) están la versión instalada, la casilla para desactivar la consulta y «Buscar ahora», que también ofrece
  una versión omitida.
- Al instalar se cierran todas las ventanas de Visor, y se reabre solo la imagen desde la que se pidió.

Solo se actualiza la copia instalada con `VisorSetup`. El paquete MSIX lo actualiza la Store, y las compilaciones sueltas no
buscan nada.

**Privacidad:** son descargas normales de GitHub, sin cookies ni identificadores. GitHub ve la dirección IP y que el programa
se llama «Visor»; no se envía nada sobre el usuario, su equipo ni sus imágenes.

## Cómo funciona

| Pieza | Qué hace |
|---|---|
| `src/update/Updater.*` | Consulta, firma y descarga, en otro hilo. Avisa a la ventana con un mensaje |
| `src/app/App.cpp` (`onUpdateChanged`) | Lleva cada cambio de estado a la interfaz |
| `src/ui/Overlay.cpp` (`drawNotice`, `drawHelp`) | El aviso y el pie de la ayuda |
| `src/setup/Setup.cpp` (`Update`) | `VisorSetup.exe /update [/open <imagen>]` |
| `packaging/sign-update.ps1` | Firma el manifiesto; lo llama `make-setup.ps1` |

1. **Consulta.** Descarga `releases/latest/download/VisorUpdate-<arquitectura>.txt`, de dos líneas: los datos y su firma
   (ECDSA P-256 con SHA-256, `r‖s` en hexadecimal).

   ```
   visor-update-1 x64 1.2.0 4531712 <SHA-256 del instalador>
   <firma de la línea anterior>
   ```

2. **Descarga.** Forma la dirección con la versión firmada: `releases/download/v<versión>/VisorSetup-<versión>-<arquitectura>.exe`.
   Comprueba tamaño y SHA-256, lo guarda en la carpeta temporal y vuelve a comprobarlo en el disco, ya bloqueado para que
   nadie lo cambie antes de ejecutarlo.
3. **Instalación.** El instalador extrae la versión nueva junto a la actual, cierra Visor e intercambia las carpetas; si el
   cambio falla, vuelve la anterior. Conserva los formatos registrados y el inicio con Windows, reabre la imagen y se borra.

Los ajustes están en `HKCU\Software\Visor\Updates` y desaparecen al desinstalar:

| Valor | Contenido |
|---|---|
| `Automatic` | `0`: consulta mensual desactivada |
| `NextCheck` | Fecha de la próxima consulta (`FILETIME`): 30 días tras una correcta, un día tras un fallo |
| `Manifest` | El último recibido. Permite repetir el aviso sin volver a conectarse; su firma se comprueba cada vez |
| `Skip` | Versión omitida |

## Seguridad

- Sin una firma válida no se ofrece ni se ejecuta nada, aunque alguien controle la red o la cuenta de GitHub.
- La firma cubre versión, arquitectura, tamaño y hash: no se puede servir el manifiesto de otra arquitectura ni hacer pasar
  una versión antigua por nueva.
- Quien controle la red o la cuenta sí puede **impedir** que llegue una actualización.
- El instalador no lleva certificado de Windows (Authenticode). Control inteligente de aplicaciones puede bloquearlo; en ese
  caso Visor ofrece la página de descarga.

## Probarlo en local

Se compila un Visor con otro nombre, otra clave y otro servidor, que no toca el instalado. En pwsh 7, desde la
raíz y con el preset `x64` ya compilado (se aprovechan sus dependencias):

```powershell
$p = "$PWD\build\prueba"
.\packaging\make-update-key.ps1 -Key $p\clave.pem -PublicKey $p\clave.pub
foreach ($v in '9.1.0', '9.0.0') {
  cmake --preset x64 -B $p\cmake "-DVCPKG_INSTALLED_DIR=$PWD\build\x64\vcpkg_installed" "-DVISOR_VERSION=$v" -DVISOR_NAME=VisorPrueba "-DVISOR_UPDATE_KEY_FILE=$p\clave.pub" -DVISOR_UPDATE_URL=http://localhost:8123/releases
  cmake --build $p\cmake --config Release --target VisorSetup
  Copy-Item $p\cmake\Release\VisorSetup.exe $p\VisorSetup-$v-x64.exe
}
$r = "$p\web\releases"
New-Item -ItemType Directory -Force $r\latest\download, $r\download\v9.1.0
Copy-Item $p\VisorSetup-9.1.0-x64.exe $r\download\v9.1.0
.\packaging\sign-update.ps1 -Setup $p\VisorSetup-9.1.0-x64.exe -Version 9.1.0 -Arch x64 -Key $p\clave.pem -PublicKey $p\clave.pub
Move-Item $p\VisorUpdate-x64.txt $r\latest\download
& $p\VisorSetup-9.0.0-x64.exe /update /open ''
python -m http.server 8123 --bind ::1 --directory $p\web
```

La 9.0.0 se abre y, al buscar actualizaciones desde la ayuda, ofrece la 9.1.0. `/update` borra el instalador al terminar.

> **No uses `/silent`, el instalador con ventana ni `VisorUninstall.exe` en estas pruebas.** Llaman a `--register` o
> `--unregister`, que escriben o borran las claves `Visor.*` de los formatos, compartidas con el Visor de verdad.

Para quitarlo, cierra VisorPrueba y borra lo que ha creado:

```powershell
Remove-Item -Recurse "$env:LOCALAPPDATA\Programs\VisorPrueba", "$env:APPDATA\Microsoft\Windows\Start Menu\Programs\VisorPrueba.lnk"
Remove-Item -Recurse HKCU:\Software\VisorPrueba, HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\VisorPrueba
```

El aviso se dibuja sin conectarse a nada con `--dump`:

```powershell
build\x64\Release\Visor.exe --dump aviso.png --show-update available --window-size 420 420 imagen.jpg
```

`--show-update` admite `available`, `downloading` y `failed`; `--window-size` es opcional, en píxeles.
