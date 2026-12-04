# dump_hang.ps1 - Capture full dumps of a wedged Sunshine stream and its virtual-display
# driver host, the moment an alt-tab freezes the stream. Uses the built-in comsvcs MiniDump
# (no procdump required). RUN ELEVATED.
#
#   powershell -ExecutionPolicy Bypass -File D:\sources\libvirtualdisplay\tools\dump_hang.ps1
#
# Dumps land in C:\CrashDumps. Grab them the instant the stream freezes, before doing anything
# else (the hung threads are the evidence).

$ErrorActionPreference = 'Continue'
$out = 'C:\CrashDumps'
New-Item -ItemType Directory -Force -Path $out | Out-Null
$stamp = Get-Date -Format 'yyyyMMdd_HHmmss'

function Save-ProcessDump([int]$ProcId, [string]$Tag) {
    $file = Join-Path $out ("{0}_{1}_{2}.dmp" -f $Tag, $ProcId, $stamp)
    Write-Information ("Dumping {0} (PID {1}) -> {2}" -f $Tag, $ProcId, $file) -InformationAction Continue
    # rundll32 takes "<dll>,<entrypoint>" as a single token; comsvcs MiniDump args: <pid> <file> full
    & rundll32.exe "C:\Windows\System32\comsvcs.dll,MiniDump" $ProcId $file full
    if (Test-Path $file) {
        Write-Information ("  OK  {0:N1} MB" -f ((Get-Item $file).Length / 1MB)) -InformationAction Continue
    } else {
        Write-Information "  FAILED (need elevation / SeDebugPrivilege?)" -InformationAction Continue
    }
}

# 1) The stream host.
$hosts = Get-Process sunshine, vibeshine -ErrorAction SilentlyContinue
if (-not $hosts) {
    Write-Information "WARNING: no sunshine/vibeshine process found." -InformationAction Continue
}
foreach ($p in $hosts) { Save-ProcessDump $p.Id $p.Name }

# 2) The WUDFHost that hosts the virtual-display driver (find it by loaded module).
$found = $false
try {
    $rows = tasklist /m SunshineVirtualDisplayDriver.dll /fo csv 2>$null | ConvertFrom-Csv
    foreach ($r in $rows) {
        if ($r.PID -match '^\d+$') {
            Save-ProcessDump ([int]$r.PID) 'WUDFHost_vdd'
            $found = $true
        }
    }
} catch {
    Write-Verbose "Could not read the loaded modules list: $($_.Exception.Message)"
}
if (-not $found) {
    Write-Information "Could not locate the VDD WUDFHost by module. Dumping all WUDFHost processes." -InformationAction Continue
    foreach ($p in (Get-Process WUDFHost -ErrorAction SilentlyContinue)) { Save-ProcessDump $p.Id 'WUDFHost' }
}

Write-Information "Done. Dumps in $out" -InformationAction Continue
