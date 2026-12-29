<#
.SYNOPSIS
  Graba trazas ETW de Visor en escenarios repetibles y resume la duración de cada fase.

.DESCRIPTION
  Usa la compilación de perfilado (preset x64-profile). Por cada escenario deja en build\perfil\<fecha>:
    <escenario>.etl         traza completa para WPA (CPU, esperas, disco, GPU o memoria, y marcadores)
    <escenario>.marcas.etl  solo los marcadores de Visor
    <escenario>.fases.txt   duración de cada fase (mediana, p95, máximo)
    <escenario>.bench.txt   salida de --bench

  La traza completa exige una consola de administrador. Con -SoloMarcadores no hace falta: basta con
  pertenecer al grupo «Usuarios del registro de rendimiento».

  Escenarios:
    arranque  abrir la misma imagen varias veces, lanzando el proceso cada vez
    formatos  abrir la imagen más grande de cada formato
    rafaga    navegación rápida: 40 pasos hacia delante y 15 de vuelta
    memoria   reservas de memoria al abrir, precargar y quedar en reposo
    manual    ventana normal, para grabar zoom y desplazamiento; se graba hasta que se cierra Visor

.EXAMPLE
  .\tools\perfil.ps1
  .\tools\perfil.ps1 -Escenario rafaga,manual -Carpeta D:\Ilustraciones
  .\tools\perfil.ps1 -SoloMarcadores
  .\tools\perfil.ps1 -Resumen build\perfil\20261229-1530\rafaga.marcas.etl
#>
[CmdletBinding(DefaultParameterSetName = 'Grabar')]
param(
    [Parameter(ParameterSetName = 'Grabar')]
    [ValidateSet('arranque', 'formatos', 'rafaga', 'memoria', 'manual')]
    [string[]]$Escenario = @('arranque', 'formatos', 'rafaga', 'memoria'),
    [Parameter(ParameterSetName = 'Grabar')][string]$Carpeta = 'D:\Ilustraciones',
    [Parameter(ParameterSetName = 'Grabar')][string]$Exe,
    [Parameter(ParameterSetName = 'Grabar')][ValidateRange(1, 50)][int]$Repeticiones = 8,
    [Parameter(ParameterSetName = 'Grabar')][ValidateSet('integrated', 'dedicated')][string]$Gpu = 'integrated',
    [Parameter(ParameterSetName = 'Grabar')][switch]$SoloMarcadores,
    [Parameter(ParameterSetName = 'Resumen', Mandatory)][string]$Resumen
)

$ErrorActionPreference = 'Stop'
$raiz = Split-Path $PSScriptRoot -Parent
$proveedor = '{5b0c6a52-8e0f-4c57-9d0b-3a1e7c2f6d84}'  # el de src/app/Trace.cpp
$sesion = 'VisorMarcadores'
$perfilMarcadores = (Join-Path $PSScriptRoot 'Visor.wprp') + '!VisorMarkers'
$extensiones = '.jpg', '.jpeg', '.png', '.apng', '.gif', '.webp', '.avif', '.jxl', '.heic', '.heif', '.hif', '.psd', '.psb', '.tif', '.tiff', '.bmp', '.svg'
$limiteSegundos = 60  # por ejecución de --bench: un cuelgue no deja la grabación abierta

# --- Resumen de los marcadores ------------------------------------------------------------------

function Get-Percentil([double[]]$Ordenados, [double]$P) {
    $Ordenados[[math]::Min($Ordenados.Count - 1, [math]::Max(0, [math]::Ceiling($P * $Ordenados.Count) - 1))]
}

function Get-Estadistica([string]$Nombre, [Collections.Generic.List[double]]$Valores) {
    $v = $Valores.ToArray()
    [array]::Sort($v)
    [pscustomobject]@{
        Fase = $Nombre; Veces = $v.Count
        'Mediana ms' = [math]::Round((Get-Percentil $v 0.5), 2)
        'p95 ms'     = [math]::Round((Get-Percentil $v 0.95), 2)
        'Max ms'     = [math]::Round($v[-1], 2)
        'Total ms'   = [math]::Round(($v | Measure-Object -Sum).Sum, 1)
    }
}

# Lee los eventos con tracerpt y empareja inicio y fin por proceso, hilo y nombre (los ámbitos se anidan).
function Get-ResumenMarcas([string]$Etl) {
    $xml = [IO.Path]::GetTempFileName()
    $abiertos = @{}
    $fases = @{}
    $formatos = @{}
    $cancelados = 0
    $fallidos = 0
    $eventos = 0
    $ilegibles = 0
    try {
        & tracerpt.exe $Etl -o $xml -of XML -lr -y | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "tracerpt no pudo leer $Etl (código $LASTEXITCODE)" }
        $lector = [Xml.XmlReader]::Create($xml)
        try {
            while ($lector.ReadToFollowing('Event')) {
                $nodo = New-Object Xml.XmlDocument
                $nodo.Load($lector.ReadSubtree())
                $evento = $nodo.DocumentElement
                $sistema = $evento['System']
                if (-not $sistema -or $sistema['Provider'].GetAttribute('Guid') -ne $proveedor) { continue }
                if (-not $evento['RenderingInfo']) { $ilegibles++; continue }  # tracerpt no supo descodificarlo
                $eventos++
                $nombre = $evento['RenderingInfo']['Task'].InnerText.Trim()
                # Sin la zona horaria: tracerpt la escribe con un minuto de error en algunos eventos.
                $hora = [datetime]::Parse(($sistema['TimeCreated'].GetAttribute('SystemTime') -replace '[+-]\d\d:\d\d$|Z$'), [cultureinfo]::InvariantCulture)
                $ejecucion = $sistema['Execution']
                $clave = "$($ejecucion.GetAttribute('ProcessID'))/$($ejecucion.GetAttribute('ThreadID'))/$nombre"
                switch ($sistema['Opcode'].InnerText) {
                    '1' {
                        if (-not $abiertos.ContainsKey($clave)) { $abiertos[$clave] = New-Object Collections.Stack }
                        $abiertos[$clave].Push($hora)
                    }
                    '2' {
                        if ($abiertos.ContainsKey($clave) -and $abiertos[$clave].Count) {
                            if (-not $fases.ContainsKey($nombre)) { $fases[$nombre] = New-Object Collections.Generic.List[double] }
                            $fases[$nombre].Add(($hora - $abiertos[$clave].Pop()).TotalMilliseconds)
                        }
                    }
                }
                if ($nombre -eq 'DecodeResult') {
                    $datos = @{}
                    foreach ($dato in $evento['EventData'].ChildNodes) { $datos[$dato.GetAttribute('Name')] = $dato.InnerText.Trim() }
                    if ($datos.cancelled -eq '1') { $cancelados++ }
                    elseif ($datos.failed -eq '1') { $fallidos++ }
                    else {
                        $tipo = $datos.format + $(if ($datos.preview -eq '1') { ' (reducida)' })
                        if (-not $formatos.ContainsKey($tipo)) { $formatos[$tipo] = New-Object Collections.Generic.List[double] }
                        $formatos[$tipo].Add([double]::Parse($datos.ms, [cultureinfo]::InvariantCulture))
                    }
                }
            }
        } finally { $lector.Dispose() }
    } finally { Remove-Item -LiteralPath $xml -ErrorAction SilentlyContinue }

    if (-not $eventos) { throw "Sin marcadores de Visor en ${Etl}: ¿es la compilación x64-profile?" }
    $pendientes = ($abiertos.Values | Measure-Object -Property Count -Sum).Sum
    'Fases (los tiempos de las anidadas están dentro de los de la fase que las contiene)'
    $fases.Keys | ForEach-Object { Get-Estadistica $_ $fases[$_] } | Sort-Object 'Total ms' -Descending | Format-Table -AutoSize | Out-String -Width 160
    "Decodificaciones terminadas por formato ($cancelados canceladas y $fallidos fallidas aparte)"
    $formatos.Keys | ForEach-Object { Get-Estadistica $_ $formatos[$_] } | Sort-Object Fase | Format-Table -AutoSize | Out-String -Width 160
    "$eventos eventos; $pendientes fases sin cerrar; $ilegibles eventos ilegibles"
}

if ($Resumen) {
    Get-ResumenMarcas (Resolve-Path -LiteralPath $Resumen).ProviderPath
    return
}

# --- Comprobaciones -----------------------------------------------------------------------------

if (-not $Exe) { $Exe = Join-Path $raiz 'build\x64-profile\Release\Visor.exe' }
if (-not (Test-Path -LiteralPath $Exe)) {
    throw "No existe $Exe. Compílalo con: cmake --preset x64-profile; cmake --build --preset x64-profile"
}
$Exe = (Resolve-Path -LiteralPath $Exe).ProviderPath
if (-not (Test-Path -LiteralPath $Carpeta)) { throw "No existe la carpeta $Carpeta. Indica otra con -Carpeta." }

$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $SoloMarcadores) {
    if (-not $admin) { throw 'La traza completa exige una consola de administrador. Sin ella, usa -SoloMarcadores.' }
    if ("$(& wpr.exe -status)" -notmatch 'not recording') { throw 'Ya hay una grabación de WPR en marcha: párala antes (wpr -status).' }
}

$imagenes = @(Get-ChildItem -LiteralPath $Carpeta -File | Where-Object { $extensiones -contains $_.Extension.ToLowerInvariant() })
# Orden ordinal: Sort-Object ordena distinto en PowerShell 5.1 y 7, y se medirían imágenes diferentes.
[array]::Sort([string[]]@($imagenes | ForEach-Object Name), $imagenes, [StringComparer]::OrdinalIgnoreCase)
if (-not $imagenes) { throw "No hay imágenes en $Carpeta." }

$salida = Join-Path $raiz ('build\perfil\' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
if (-not $SoloMarcadores) {
    $libre = (Get-PSDrive (Split-Path $raiz -Qualifier).TrimEnd(':')).Free
    if ($libre -lt 6GB) { throw 'Hacen falta al menos 6 GB libres en el disco del proyecto para las trazas.' }
}
New-Item -ItemType Directory -Force $salida | Out-Null

# --- Grabación ----------------------------------------------------------------------------------

function Invoke-Nativo([string]$Programa, [string[]]$Argumentos) {
    $texto = & $Programa @Argumentos 2>&1 | Out-String
    if ($LASTEXITCODE -ne 0) { throw "$Programa $($Argumentos -join ' ') falló ($LASTEXITCODE): $texto" }
}

function Invoke-Bench([string]$Informe, [string]$Imagen, [string[]]$Opciones = @()) {
    $temporal = [IO.Path]::GetTempFileName()
    try {
        $argumentos = @('--gpu', $Gpu, '--bench') + $Opciones + "`"$Imagen`""
        $proceso = Start-Process -FilePath $Exe -ArgumentList $argumentos -RedirectStandardOutput $temporal -PassThru
        $null = $proceso.Handle  # sin esto ExitCode queda vacío
        $aviso = ''
        if (-not $proceso.WaitForExit($limiteSegundos * 1000)) {
            $proceso.Kill()
            $proceso.WaitForExit()
            $aviso = "  detenido: no terminó en $limiteSegundos s`r`n"
        } elseif ($proceso.ExitCode -ne 0) { $aviso = "  código de salida $($proceso.ExitCode)`r`n" }
        if ($aviso) { Write-Warning "$(Split-Path $Imagen -Leaf): $($aviso.Trim())" }
        $texto = [IO.File]::ReadAllText($temporal, [Text.Encoding]::UTF8)
        [IO.File]::AppendAllText($Informe, "# $(Split-Path $Imagen -Leaf) $($Opciones -join ' ')`r`n$aviso$texto`r`n")
    } finally { Remove-Item -LiteralPath $temporal -ErrorAction SilentlyContinue }
}

# Imagen de partida de la ráfaga: con sitio por delante para los 40 pasos si la carpeta lo permite.
$inicio = $imagenes[[math]::Max(0, [math]::Min([int]($imagenes.Count / 4), $imagenes.Count - 46))].FullName

$acciones = @{
    arranque = { param($informe) for ($i = 0; $i -lt $Repeticiones; $i++) { Invoke-Bench $informe $inicio } }
    formatos = {
        param($informe)
        $imagenes | Group-Object { $_.Extension.ToLowerInvariant() -replace 'jpeg', 'jpg' -replace 'tiff', 'tif' } | ForEach-Object {
            Invoke-Bench $informe ($_.Group | Sort-Object Length -Descending | Select-Object -First 1).FullName
        }
    }
    rafaga   = { param($informe) Invoke-Bench $informe $inicio @('--burst', '40', '--burst-ms', '33', '--burst-return', '15') }
    memoria  = { param($informe) Invoke-Bench $informe $inicio @('--settle') }
    manual   = {
        param($informe)
        Write-Host '  Usa Visor (zoom, desplazamiento, navegación) y ciérralo para terminar. Mejor menos de 30 s.'
        (Start-Process -FilePath $Exe -ArgumentList @('--gpu', $Gpu, "`"$inicio`"") -PassThru).WaitForExit()
    }
}
# GPU.light: el perfil GPU completo registra cada llamada al sistema y fallo de página con su pila y falsea los tiempos.
$perfiles = @{
    arranque = 'CPU', 'DiskIO', 'GPU.light'
    formatos = 'CPU', 'DiskIO'
    rafaga   = 'CPU', 'DiskIO', 'GPU.light'
    memoria  = 'Heap', 'VirtualAllocation'
    manual   = 'CPU', 'GPU.light'
}

foreach ($nombre in $Escenario) {
    Write-Host "[$nombre] grabando..."
    $base = Join-Path $salida $nombre
    $marcas = "$base.marcas.etl"
    $grabando = $false
    $marcando = $false
    $heap = $false
    try {
        if (-not $SoloMarcadores) {
            if ($nombre -eq 'memoria') {
                $heap = $true  # opción del registro para Visor.exe; se quita al terminar
                Invoke-Nativo 'wpr.exe' @('-HeapTracingConfig', 'Visor.exe', 'enable')
            }
            $argumentos = @($perfiles[$nombre] | ForEach-Object { '-start'; $_ }) + '-start', $perfilMarcadores, '-filemode'
            Invoke-Nativo 'wpr.exe' $argumentos
            $grabando = $true
        }
        Invoke-Nativo 'logman.exe' @('start', $sesion, '-p', $proveedor, '0xffffffffffffffff', '5', '-bs', '256', '-nb', '16', '64', '-o', $marcas, '-ets')
        $marcando = $true
        & $acciones[$nombre] "$base.bench.txt"
        Invoke-Nativo 'logman.exe' @('stop', $sesion, '-ets')
        $marcando = $false
        if ($grabando) {
            Write-Host "[$nombre] guardando la traza..."
            Invoke-Nativo 'wpr.exe' @('-stop', "$base.etl", "Visor: $nombre")
            $grabando = $false
        }
    } finally {
        # Pase lo que pase (error o Ctrl+C) no queda nada grabando ni la opción de heap puesta.
        if ($marcando) { & logman.exe stop $sesion -ets | Out-Null }
        if ($grabando) { & wpr.exe -cancel | Out-Null }
        if ($heap) { & wpr.exe -HeapTracingConfig Visor.exe disable | Out-Null }
    }
    Get-ResumenMarcas $marcas | Set-Content "$base.fases.txt" -Encoding UTF8
}

Write-Host "`nResultados en $salida"
Get-ChildItem $salida | Sort-Object Name | Format-Table Name, @{ n = 'MB'; e = { [math]::Round($_.Length / 1MB, 1) } } -AutoSize
if (-not $SoloMarcadores) {
    Write-Host "Para ver los nombres de las funciones en WPA, antes de abrirlo:"
    Write-Host "  `$env:_NT_SYMBOL_PATH = '$(Split-Path $Exe);srv*C:\Symbols*https://msdl.microsoft.com/download/symbols'"
}
