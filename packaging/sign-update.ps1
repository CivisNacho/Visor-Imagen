<#
Firma un instalador para que Visor lo ofrezca como actualización (src/update). Lo llama make-setup.ps1.

  .\packaging\sign-update.ps1 -Setup build\setup\VisorSetup-1.2.0-x64.exe -Version 1.2.0 -Arch x64

Salida, junto al instalador: VisorUpdate-<arquitectura>.txt, que se sube a la release con él.
#>
param([Parameter(Mandatory)][string]$Setup, [Parameter(Mandatory)][string]$Version, [Parameter(Mandatory)][string]$Arch,
      [string]$Key = (Join-Path $HOME '.visor\update-key.pem'),
      [string]$PublicKey = (Join-Path $PSScriptRoot 'update-key.pub'))
$ErrorActionPreference = 'Stop'
$ecdsa = [Security.Cryptography.ECDsa]::Create()
$ecdsa.ImportFromPem([IO.File]::ReadAllText($Key))
$point = $ecdsa.ExportParameters($false).Q
if ([Convert]::ToHexString($point.X + $point.Y) -ne [IO.File]::ReadAllText($PublicKey).Trim()) {
  throw "$Key no es la clave de $PublicKey, la que lleva Visor dentro: nadie aceptaría la actualización."
}
$file = Get-Item $Setup
$body = "visor-update-1 $Arch $Version $($file.Length) $((Get-FileHash $file -Algorithm SHA256).Hash.ToLower())"
$signature = $ecdsa.SignData([Text.Encoding]::ASCII.GetBytes($body), [Security.Cryptography.HashAlgorithmName]::SHA256)
$manifest = Join-Path $file.DirectoryName "VisorUpdate-$Arch.txt"
[IO.File]::WriteAllText($manifest, "$body`n$([Convert]::ToHexString($signature).ToLower())`n")
$manifest
