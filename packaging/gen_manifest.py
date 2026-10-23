"""Regenera AppxManifest.xml.in con los formatos de src/app/Registration.cpp (kFormats)."""
import re
from pathlib import Path

here = Path(__file__).parent
src = (here.parent / "src/app/Registration.cpp").read_text(encoding="utf-8")
groups = {}
for ext, name in re.findall(r'\{L"(\w+)", L"([^"]+)"\}', src):
    groups.setdefault(name, []).append(ext)

assoc = ""
for name, exts in groups.items():
    types = "".join(f"\n              <uap:FileType>.{e}</uap:FileType>" for e in exts)
    assoc += f"""        <uap:Extension Category="windows.fileTypeAssociation">
          <uap:FileTypeAssociation Name="visor{exts[0]}">
            <uap:DisplayName>{name}</uap:DisplayName>
            <uap:Logo>Assets\\Square44x44Logo.png</uap:Logo>
            <uap:SupportedFileTypes>{types}
            </uap:SupportedFileTypes>
          </uap:FileTypeAssociation>
        </uap:Extension>
"""

manifest = f"""<?xml version="1.0" encoding="utf-8"?>
<!-- Plantilla: make-msix.ps1 sustituye @IDENTITY@, @PUBLISHER@, @VERSION@, @ARCH@ y @PUBLISHER_DISPLAY@. -->
<Package xmlns="http://schemas.microsoft.com/appx/manifest/foundation/windows10"
         xmlns:uap="http://schemas.microsoft.com/appx/manifest/uap/windows10"
         xmlns:rescap="http://schemas.microsoft.com/appx/manifest/foundation/windows10/restrictedcapabilities"
         IgnorableNamespaces="uap rescap">
  <Identity Name="@IDENTITY@" Publisher="@PUBLISHER@" Version="@VERSION@" ProcessorArchitecture="@ARCH@"/>
  <Properties>
    <DisplayName>Visor</DisplayName>
    <PublisherDisplayName>@PUBLISHER_DISPLAY@</PublisherDisplayName>
    <Logo>Assets\\StoreLogo.png</Logo>
  </Properties>
  <Dependencies>
    <TargetDeviceFamily Name="Windows.Desktop" MinVersion="10.0.17763.0" MaxVersionTested="10.0.26100.0"/>
  </Dependencies>
  <Resources>
    <Resource Language="es-ES"/>
  </Resources>
  <Applications>
    <Application Id="Visor" Executable="Visor.exe" EntryPoint="Windows.FullTrustApplication">
      <uap:VisualElements DisplayName="Visor" Description="Visor de imágenes rápido para Windows"
                          BackgroundColor="transparent" Square150x150Logo="Assets\\Square150x150Logo.png"
                          Square44x44Logo="Assets\\Square44x44Logo.png">
        <uap:DefaultTile Wide310x150Logo="Assets\\Wide310x150Logo.png" Square71x71Logo="Assets\\Square71x71Logo.png"
                         Square310x310Logo="Assets\\Square310x310Logo.png"/>
        <uap:SplashScreen Image="Assets\\SplashScreen.png"/>
      </uap:VisualElements>
      <Extensions>
{assoc}      </Extensions>
    </Application>
  </Applications>
  <Capabilities>
    <rescap:Capability Name="runFullTrust"/>
  </Capabilities>
</Package>
"""
(here / "AppxManifest.xml.in").write_text(manifest, encoding="utf-8")
