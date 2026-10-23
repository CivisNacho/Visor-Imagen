<#
Genera los paquetes MSIX de Visor (x64, x86, arm64), un .msixbundle y, sin firma, un .msixupload para la Store.

  .\packaging\make-msix.ps1                       # los tres, sin firmar (Partner Center firma al publicar)
  .\packaging\make-msix.ps1 -Arch x64 -DevCert    # solo x64, firmado con un certificado de pruebas
  .\packaging\make-msix.ps1 -Identity <Name> -Publisher <CN=...> -PublisherDisplayName <nombre> -Version 1.0.1.0

Identity y Publisher salen de Partner Center (Gestión de productos > Identidad del producto).
La versión debe acabar en .0 (la Store reserva el cuarto número).
Salida: build\msix\
#>
param(
  [string[]]$Arch = @('x64', 'x86', 'arm64'),  # con -File llega «x86,arm64» como un solo texto: se separa abajo
  [string]$Identity = 'Visor.Dev',
  [string]$Publisher = 'CN=VisorDev',
  [string]$PublisherDisplayName = 'Visor',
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
if ($DevCert) { $Publisher = 'CN=VisorDev' }

New-Item -ItemType Directory -Force $out | Out-Null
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
  Copy-Item (Join-Path $root 'THIRD_PARTY_NOTICES.txt') $layout
  Copy-Item -Recurse "$PSScriptRoot\Assets" "$layout\Assets"
  (Get-Content "$PSScriptRoot\AppxManifest.xml.in" -Raw -Encoding UTF8).
    Replace('@IDENTITY@', $Identity).Replace('@PUBLISHER@', $Publisher).Replace('@VERSION@', $Version).
    Replace('@ARCH@', $a).Replace('@PUBLISHER_DISPLAY@', $PublisherDisplayName) |
    Set-Content "$layout\AppxManifest.xml" -Encoding UTF8
  # Índice de recursos (escalas de los iconos).
  $cfg = Join-Path $out "priconfig-$a.xml"
  & $makepri createconfig /cf $cfg /dq es-ES /pv 10.0.0 /o | Out-Null; if ($LASTEXITCODE) { throw 'makepri createconfig' }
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
