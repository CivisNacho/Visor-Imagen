# Compara abrir una imagen con un arranque normal y con un Visor residente (--resident), alternando ambos casos.
#   tools\residente.ps1 D:\Fotos\a.jpg, D:\Fotos\b.png [-Veces 4] [-Exe build\x64\Release\Visor.exe]
# Los tiempos van de la creación del proceso que lanza la imagen a la imagen presentada. «retirado» es el residente
# después de que se le quite toda la RAM (EmptyWorkingSet), como haría Windows si otra aplicación la necesitara.
# Las ventanas quedan fuera de la pantalla y no roban el foco.
param(
    [Parameter(Mandatory)][string[]]$Imagenes,
    [int]$Veces = 4,
    [string]$Exe = "$PSScriptRoot\..\build\x64\Release\Visor.exe"
)
$ErrorActionPreference = 'Stop'
$Exe = (Resolve-Path $Exe).Path
Add-Type -Namespace VisorTest -Name Native -MemberDefinition @'
[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr FindWindowExW(IntPtr parent, IntPtr after, string cls, string title);
[DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern IntPtr GetPropW(IntPtr hwnd, string name);
[DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr hwnd, out uint id);
[DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr hwnd);
[DllImport("psapi.dll")] public static extern bool EmptyWorkingSet(IntPtr process);
'@

function Find-ResidentWindow([int]$Id) {
    $hwnd = [IntPtr]::Zero
    while (($hwnd = [VisorTest.Native]::FindWindowExW([IntPtr]::Zero, $hwnd, 'VisorWindow', [NullString]::Value)) -ne [IntPtr]::Zero) {
        $owner = 0u
        [void][VisorTest.Native]::GetWindowThreadProcessId($hwnd, [ref]$owner)
        if ($owner -eq $Id -and [VisorTest.Native]::GetPropW($hwnd, 'VisorResident') -ne [IntPtr]::Zero) { return $hwnd }
    }
    return [IntPtr]::Zero
}
function Wait-Until([scriptblock]$Condition, [string]$What) {
    $limit = [Diagnostics.Stopwatch]::StartNew()
    while (-not (& $Condition)) {
        if ($limit.Elapsed.TotalSeconds -gt 10) { throw "Sin respuesta: $What" }
        Start-Sleep -Milliseconds 5
    }
}
function Get-Median([double[]]$Values) {
    $sorted = @($Values | Sort-Object); $n = $sorted.Count
    if ($n % 2) { $sorted[($n - 1) / 2] } else { ($sorted[$n / 2 - 1] + $sorted[$n / 2]) / 2 }
}
function Get-Memory([int]$Id) {
    $c = Get-CimInstance Win32_PerfRawData_PerfProc_Process -Filter "IDProcess=$Id"
    '{0:n1} MB privados, {1:n1} MB en total, {2:n1} MB comprometidos' -f ($c.WorkingSetPrivate / 1MB), ($c.WorkingSet / 1MB), ($c.PrivateBytes / 1MB)
}
# En reposo debe ser 0: cualquier otra cosa es un bucle que no duerme.
function Get-IdleCpu([Diagnostics.Process]$Process) {
    $Process.Refresh(); $start = $Process.TotalProcessorTime
    Start-Sleep -Milliseconds 1500
    $Process.Refresh()
    'CPU en reposo {0:n1} % de un núcleo' -f (($Process.TotalProcessorTime - $start).TotalMilliseconds / 15)
}
function Read-Log { if (Test-Path $log) { @(Get-Content $log | Where-Object { $_ -like 'resident ok=*' }) } else { @() } }

$log = Join-Path ([IO.Path]::GetTempPath()) "visor-residente-$PID.txt"
$resident = Start-Process $Exe -ArgumentList '--resident', '--bench' -RedirectStandardOutput $log -PassThru
try {
    Wait-Until { (Find-ResidentWindow $resident.Id) -ne [IntPtr]::Zero } 'el residente no arranca'
    $window = Find-ResidentWindow $resident.Id
    "Residente en espera: $(Get-Memory $resident.Id), $(Get-IdleCpu $resident)"

    $open = {
        param($Image)
        $before = @(Read-Log).Count
        $launcher = Start-Process $Exe -ArgumentList "`"$Image`"" -PassThru
        if (-not $launcher.WaitForExit(10000)) { $launcher.Kill(); throw "El residente no aceptó $Image" }
        Wait-Until { @(Read-Log).Count -gt $before } "imagen $Image"
        Wait-Until { -not [VisorTest.Native]::IsWindowVisible($window) } 'el residente no se oculta'
        $line = @(Read-Log)[-1]
        if ($line -notmatch 'ok=1 launch_to_full_ms=([\d.]+) open_to_full_ms=([\d.]+)') { throw $line }
        Write-Verbose $line
        [double]$Matches[1]
    }
    foreach ($image in $Imagenes) {
        $image = (Resolve-Path -LiteralPath $image).Path
        $times = @{ normal = @(); residente = @(); retirado = @() }
        for ($i = 0; $i -lt $Veces; $i++) {
            $text = & $Exe --bench $image | Out-String
            if ($text -notmatch 'process_start_to_full_ms=([\d.]+)') { throw $text }
            $times.normal += [double]$Matches[1]
            $times.residente += & $open $image
            [void][VisorTest.Native]::EmptyWorkingSet($resident.Handle)
            $times.retirado += & $open $image
        }
        '{0}: normal {1:n0} ms, residente {2:n0} ms, retirado {3:n0} ms   [{4} | {5} | {6}]' -f (Split-Path $image -Leaf),
            (Get-Median $times.normal), (Get-Median $times.residente), (Get-Median $times.retirado),
            (($times.normal | ForEach-Object { '{0:n0}' -f $_ }) -join ' '),
            (($times.residente | ForEach-Object { '{0:n0}' -f $_ }) -join ' '),
            (($times.retirado | ForEach-Object { '{0:n0}' -f $_ }) -join ' ')
    }
    "Residente tras usarlo: $(Get-Memory $resident.Id), $(Get-IdleCpu $resident)"
    & $Exe --resident-exit | Out-Null
    Wait-Until { $resident.HasExited } '--resident-exit'
    "Residente cerrado (código $($resident.ExitCode))"
} finally {
    if (-not $resident.HasExited) { $resident.Kill() }
    Remove-Item $log -ErrorAction SilentlyContinue
}
