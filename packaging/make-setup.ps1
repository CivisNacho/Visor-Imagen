<#
Genera el instalador de Visor (un solo .exe, para el usuario actual y sin administrador). Ejecutar con pwsh 7.

  .\packaging\make-setup.ps1               # x64
  .\packaging\make-setup.ps1 -Arch arm64

La versión es VISOR_VERSION, en CMakeLists.txt.
Salida: build\setup\VisorSetup-<versión>-<arquitectura>.exe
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
