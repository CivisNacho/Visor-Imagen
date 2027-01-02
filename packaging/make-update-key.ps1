<#
Crea, una sola vez, la clave con la que se firman las actualizaciones (ECDSA P-256). Ejecutar con pwsh 7.

  .\packaging\make-update-key.ps1

La privada queda fuera del repositorio, en %USERPROFILE%\.visor\update-key.pem: guarda una copia en otro sitio y no la
compartas. Si se pierde, las copias ya instaladas no aceptarán más actualizaciones; si alguien la consigue, podrá firmarlas.
La pública va en packaging\update-key.pub, que se sube al repositorio y se compila dentro de Visor.
#>
param([string]$Key = (Join-Path $HOME '.visor\update-key.pem'),
      [string]$PublicKey = (Join-Path $PSScriptRoot 'update-key.pub'))
$ErrorActionPreference = 'Stop'
if (Test-Path $Key) { throw "Ya hay una clave en $Key. Cambiarla dejaría sin actualizaciones a las copias instaladas." }
if (Test-Path $PublicKey) { throw "Ya hay una clave pública en $PublicKey, y falta su privada en $Key. Recupérala de la copia." }
$ecdsa = [Security.Cryptography.ECDsa]::Create([Security.Cryptography.ECCurve]::CreateFromFriendlyName('nistP256'))
$point = $ecdsa.ExportParameters($false).Q
New-Item -ItemType Directory -Force (Split-Path $Key) | Out-Null
[IO.File]::WriteAllText($Key, $ecdsa.ExportPkcs8PrivateKeyPem() + "`n")
[IO.File]::WriteAllText($PublicKey, [Convert]::ToHexString($point.X + $point.Y).ToLower() + "`n")
"Clave privada: $Key  (guarda una copia en otro sitio)"
"Clave pública: $PublicKey  (súbela al repositorio)"
