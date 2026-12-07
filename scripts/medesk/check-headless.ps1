# Read-only Windows diagnostics. Nothing is installed, started, or uploaded.
$ErrorActionPreference = 'Stop'

Write-Host "=== Signed virtual display drivers (driver store / PnP) ==="
try {
    $rows = @(Get-CimInstance Win32_PnPSignedDriver |
        Where-Object {
            $_.DeviceName -match 'USB Mobile Monitor|Virtual Display Driver|MttVDD' -or
            $_.DriverProviderName -match 'Amyuni|VirtualDrivers'
        })
    if ($rows.Count -eq 0) { Write-Host 'No matching signed driver records found.' }
    $rows | Select-Object DeviceName, DriverProviderName, IsSigned, DriverVersion, InfName |
        Format-Table -AutoSize
} catch { Write-Warning 'Could not query signed driver records.' }

Write-Host "=== Present display/monitor devices ==="
try {
    Get-PnpDevice -PresentOnly -Class Display,Monitor |
        Select-Object Class, Status, FriendlyName | Format-Table -AutoSize
} catch { Write-Warning 'Could not query currently present display devices.' }

Write-Host "=== Display surfaces visible in this Windows session ==="
try {
    Add-Type -AssemblyName System.Windows.Forms
    [System.Windows.Forms.Screen]::AllScreens | ForEach-Object {
        [pscustomobject]@{
            Device = $_.DeviceName
            Width = $_.Bounds.Width
            Height = $_.Bounds.Height
            Primary = $_.Primary
        }
    } | Format-Table -AutoSize
} catch { Write-Warning 'Could not enumerate this session’s active display surfaces.' }

Write-Host "=== Installed remote desktop services ==="
try {
    $svc = @(Get-CimInstance Win32_Service |
        Where-Object { $_.Name -in @('CrossDeskService','medeskService') })
    if ($svc.Count -eq 0) { Write-Host 'Neither CrossDeskService nor medeskService was found.' }
    $svc | Select-Object Name, State, StartMode | Format-Table -AutoSize
} catch { Write-Warning 'Could not query service status.' }
Write-Host 'Driver present does not mean a virtual monitor is active; active does not prove capture works.'
Write-Host 'Run in the affected console session, not inside a Microsoft RDP session.'
