<#
Genera los paquetes MSIX de Visor (x64 y arm64 por defecto), un .msixbundle y, sin firma, un .msixupload para la Store.

  .\packaging\make-msix.ps1                       # x64 y arm64, sin firmar (Partner Center firma al publicar)
  .\packaging\make-msix.ps1 -Arch x64 -DevCert    # solo x64, firmado con un certificado de pruebas
  .\packaging\make-msix.ps1 -Identity <Name> -Publisher <CN=...> -PublisherDisplayName <nombre> -Version 1.0.1.0

Identity y Publisher salen de Partner Center (Gestión de productos > Identidad del producto); los valores por defecto
son los de la ficha de la Store (9NPJ1GHN8F0N). Ejecutar con pwsh 7: el script es UTF-8 sin BOM.
La versión debe acabar en .0 (la Store reserva el cuarto número).
Salida: build\msix\
#>
param(
  [string[]]$Arch = @('x64', 'arm64'),  # con -File llega «x64,arm64» como un solo texto: se separa abajo
  [string]$Identity = 'NachoGarcaGmez.Visor-Visordeimgenes',
  [string]$Publisher = 'CN=DA0ED678-FA79-4B56-A0A1-FF73C9058BEB',
  [string]$PublisherDisplayName = "Nacho Garc$([char]0xED)a G$([char]0xF3)mez",
  [string]$Version = '1.0.0.0',
  [switch]$DevCert,          # crea/usa un certificado autofirmado (Publisher = CN=VisorDev) y firma
  [string]$PfxPath,
  [string]$PfxPassword,
  [switch]$SkipBuild
)
$ErrorActionPreference = 'Stop'
$Arch = @($Arch | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
foreach ($a in $Arch) { if ($a -notin 'x64', 'x86', 'arm64') { throw "Arquitectura desconocida: $a (x64, x86 o arm64)" } }
$root = Split-Path $PSScriptRoot
$out = Join-Path $root 'build\msix'
$kit = Get-ChildItem 'C:\Program Files (x86)\Windows Kits\10\bin\10.*\x64\makeappx.exe' | Sort-Object FullName | Select-Object -Last 1
$kitBin = Split-Path $kit.FullName
$makeappx = "$kitBin\makeappx.exe"; $makepri = "$kitBin\makepri.exe"; $signtool = "$kitBin\signtool.exe"
$vcRedist = Get-ChildItem 'C:\Program Files*\Microsoft Visual Studio\*\*\VC\Redist\MSVC\14.*' |
  Sort-Object Name | Select-Object -Last 1 -ExpandProperty FullName
$dumpbin = Get-ChildItem 'C:\Program Files*\Microsoft Visual Studio\*\*\VC\Tools\MSVC\*\bin\Hostx64\x64\dumpbin.exe' |
  Sort-Object FullName | Select-Object -Last 1 -ExpandProperty FullName
if (-not $vcRedist) { throw 'No se encontró VC\Redist\MSVC en Visual Studio' }
if (-not $dumpbin) { throw 'No se encontró dumpbin.exe en Visual Studio' }
if ($DevCert) { $Publisher = 'CN=VisorDev' }

# DLLs del sistema operativo (Windows 10 1809+): el resto de dependencias deben ir encapsuladas en el paquete.
$osDlls = @(
  'KERNEL32.dll', 'USER32.dll', 'GDI32.dll', 'SHELL32.dll', 'ADVAPI32.dll', 'SHLWAPI.dll', 'ole32.dll', 'OLEAUT32.dll',
  'd3d11.dll', 'dxgi.dll', 'd2d1.dll', 'DWrite.dll', 'dcomp.dll', 'dwmapi.dll', 'WindowsCodecs.dll', 'PROPSYS.dll'
)
$expectedMachine = @{ x64 = '8664'; arm64 = 'AA64'; x86 = '14C' }

New-Item -ItemType Directory -Force $out | Out-Null
Get-ChildItem $out -Filter "Visor_${Version}_*.msix" -ErrorAction SilentlyContinue | Remove-Item -Force
Get-ChildItem $out -Directory -Filter 'layout-*' -ErrorAction SilentlyContinue | Remove-Item -Recurse -Force
Get-ChildItem $out -Filter 'priconfig-*.xml' -ErrorAction SilentlyContinue | Remove-Item -Force
$packages = @()
foreach ($a in $Arch) {
  if (-not $SkipBuild) {
    cmake --preset $a; if ($LASTEXITCODE) { throw "configure $a" }
    cmake --build --preset "$a-release"; if ($LASTEXITCODE) { throw "build $a" }
  }
  $bin = Join-Path $root "build\$a\Release"
  $layout = Join-Path $out "layout-$a"
  Remove-Item -Recurse -Force $layout -ErrorAction SilentlyContinue
  New-Item -ItemType Directory -Force $layout | Out-Null
  foreach ($f in 'Visor.exe', 'VisorDecode.exe', 'heif.dll', 'libde265.dll') { Copy-Item "$bin\$f" $layout }
  # Encapsular el runtime C/C++ de MSVC (msvcp140*.dll, vcruntime140*.dll, concrt140.dll) en el propio paquete.
  # En ARM64 se excluye vcruntime140_1.dll: es ARM64EC (cabecera PE x64) y ARM64 nativo no lo usa.
  $crtDir = Join-Path $vcRedist "$a\Microsoft.VC143.CRT"
  $crtDlls = Get-ChildItem $crtDir -Filter '*.dll' | Where-Object {
    $_.Name -match '^(msvcp140|vcruntime140|concrt140)' -and -not ($a -eq 'arm64' -and $_.Name -eq 'vcruntime140_1.dll')
  }
  foreach ($dll in $crtDlls) {
    Copy-Item $dll.FullName $layout -Force
    Copy-Item $dll.FullName $bin -Force
  }
  # Verificar que todos los binarios tengan la arquitectura correcta y que no falte ninguna DLL no perteneciente al SO.
  $packagedFiles = Get-ChildItem $layout -File | Select-Object -ExpandProperty Name
  foreach ($pe in Get-ChildItem $layout -File | Where-Object { $_.Extension -in '.exe', '.dll' }) {
    $headers = & $dumpbin /headers $pe.FullName
    if (-not ($headers | Select-String "^\s*$($expectedMachine[$a])\s+machine")) {
      throw "$($pe.Name) no tiene la arquitectura esperada ($a)"
    }
    $deps = & $dumpbin /dependents $pe.FullName |
      ForEach-Object { if ($_ -match '^\s+([A-Za-z0-9_.-]+\.dll)\s*$') { $Matches[1] } }
    foreach ($dep in $deps) {
      if ($dep -match '^(api-ms-win-|ext-ms-win-)') { continue }
      if ($dep -in $osDlls) { continue }
      if ($dep -notin $packagedFiles) {
        throw "$($pe.Name) ($a) depende de $dep, que no está encapsulada en el paquete"
      }
    }
  }
  Copy-Item (Join-Path $root 'THIRD_PARTY_NOTICES.txt') $layout
  Copy-Item -Recurse "$PSScriptRoot\Assets" "$layout\Assets"
  [System.IO.File]::WriteAllText(
    "$layout\AppxManifest.xml",
    [System.IO.File]::ReadAllText("$PSScriptRoot\AppxManifest.xml.in", [System.Text.Encoding]::UTF8).
      Replace('@IDENTITY@', $Identity).Replace('@PUBLISHER@', $Publisher).Replace('@VERSION@', $Version).
      Replace('@ARCH@', $a).Replace('@PUBLISHER_DISPLAY@', $PublisherDisplayName),
    (New-Object System.Text.UTF8Encoding($false))
  )
  # Índice de recursos (escalas de los iconos).
  $cfg = Join-Path $out "priconfig-$a.xml"
  & $makepri createconfig /cf $cfg /dq es-ES /pv 10.0.0 /o | Out-Null; if ($LASTEXITCODE) { throw 'makepri createconfig' }
  # Sin <packaging>: makepri no separa resources.scale-200.pri. Al separarlo, los logos que solo existen a escala 200
  # quedan sin candidatos en resources.pri y la Store los da por ausentes.
  $xml = [xml](Get-Content $cfg -Raw)
  $xml.resources.RemoveChild($xml.resources.packaging) | Out-Null
  $xml.Save($cfg)
  & $makepri new /pr $layout /cf $cfg /mn "$layout\AppxManifest.xml" /of "$layout\resources.pri" /o | Out-Null
  if ($LASTEXITCODE) { throw 'makepri new' }
  $pkg = Join-Path $out "Visor_${Version}_$a.msix"
  & $makeappx pack /d $layout /p $pkg /o /nv; if ($LASTEXITCODE) { throw "makeappx $a" }
  $packages += $pkg
}

# Bundle con todas las arquitecturas compiladas (la Store sirve la que corresponde a cada equipo).
$bundleDir = Join-Path $out 'bundle-input'
Remove-Item -Recurse -Force $bundleDir -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $bundleDir | Out-Null
$packages | ForEach-Object { Copy-Item $_ $bundleDir }
$bundle = Join-Path $out "Visor_${Version}.msixbundle"
& $makeappx bundle /d $bundleDir /p $bundle /bv $Version /o; if ($LASTEXITCODE) { throw 'makeappx bundle' }

if ($DevCert -or $PfxPath) {
  if ($DevCert) {
    $cert = Get-ChildItem Cert:\CurrentUser\My | Where-Object Subject -eq $Publisher | Select-Object -First 1
    if (-not $cert) {
      $cert = New-SelfSignedCertificate -Type Custom -Subject $Publisher -KeyUsage DigitalSignature -FriendlyName 'Visor (pruebas)' `
        -CertStoreLocation Cert:\CurrentUser\My -TextExtension @('2.5.29.37={text}1.3.6.1.5.5.7.3.3', '2.5.29.19={text}')
    }
    Export-Certificate -Cert $cert -FilePath (Join-Path $out 'VisorDev.cer') | Out-Null
    $signArgs = @('/sha1', $cert.Thumbprint)
  } else {
    $signArgs = @('/f', $PfxPath)
    if ($PfxPassword) { $signArgs += '/p', $PfxPassword }
  }
  foreach ($f in @($packages) + $bundle) {
    & $signtool sign /fd SHA256 @signArgs $f; if ($LASTEXITCODE) { throw "signtool $f" }
  }
} else {
  # Para la Store: .msixupload = zip con el bundle; Partner Center lo firma.
  $upload = Join-Path $out "Visor_${Version}.msixupload"
  Remove-Item $upload -ErrorAction SilentlyContinue
  Compress-Archive -Path $bundle -DestinationPath "$upload.zip" -Force
  Move-Item "$upload.zip" $upload -Force
  Write-Host "Subir a Partner Center: $upload"
}
Write-Host "Paquetes en $out"
