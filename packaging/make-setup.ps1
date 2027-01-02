<#
Genera el instalador de Visor (un solo .exe, para el usuario actual y sin administrador). Ejecutar con pwsh 7.

  .\packaging\make-setup.ps1               # x64
  .\packaging\make-setup.ps1 -Arch arm64

La versión es VISOR_VERSION, en CMakeLists.txt.
Salida: build\setup\VisorSetup-<versión>-<arquitectura>.exe y, firmado con la clave de make-update-key.ps1,
VisorUpdate-<arquitectura>.txt. En la release (etiqueta v<versión>) van los dos: sin el segundo no llega como actualización.
#>
param([ValidateSet('x64', 'x86', 'arm64')][string]$Arch = 'x64')
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$out = Join-Path $root 'build\setup'
Push-Location $root
try {
  cmake --preset $Arch; if ($LASTEXITCODE) { throw "configure $Arch" }
  cmake --build --preset "$Arch-release" --target VisorSetup; if ($LASTEXITCODE) { throw "build $Arch" }
} finally { Pop-Location }
$setup = Join-Path $root "build\$Arch\Release\VisorSetup.exe"
$version = (Get-Item $setup).VersionInfo.ProductVersion
New-Item -ItemType Directory -Force $out | Out-Null
$target = Join-Path $out "VisorSetup-$version-$Arch.exe"
Move-Item $setup $target -Force
"$target  ($([math]::Round((Get-Item $target).Length / 1MB, 1)) MB)"
$manifest = Join-Path $out "VisorUpdate-$Arch.txt"
Remove-Item $manifest -ErrorAction Ignore  # el de otra versión
if (Test-Path (Join-Path $HOME '.visor\update-key.pem')) {
  & (Join-Path $PSScriptRoot 'sign-update.ps1') -Setup $target -Version $version -Arch $Arch
} else {
  Write-Warning 'Sin clave de actualizaciones (make-update-key.ps1): este instalador no llegará a las copias instaladas.'
}
