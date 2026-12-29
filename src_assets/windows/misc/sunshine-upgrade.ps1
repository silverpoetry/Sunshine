<#
.SYNOPSIS
Stops Sunshine only when file installation begins and restores it on failure.
.PARAMETER Action
Prepare snapshots the running installation; Complete restores its start mode;
Recover restores backed-up executables and the previous running state.
.PARAMETER RootDir
Absolute installation directory selected in the installer.
.PARAMETER StatePath
Installer-private state file in the NSIS plugin directory.
#>
param(
    [ValidateSet('Prepare', 'Complete', 'Recover')][string]$Action,
    [Parameter(Mandatory = $true)][string]$RootDir,
    [Parameter(Mandatory = $true)][string]$StatePath
)
$ErrorActionPreference = 'Stop'
$root = [IO.Path]::GetFullPath($RootDir).TrimEnd('\')
if ($root -eq [IO.Path]::GetPathRoot($root).TrimEnd('\')) {
    throw 'The installation directory must not be a drive root.'
}
$serviceName = 'SunshineService'
$serviceKey = 'HKLM:\SYSTEM\CurrentControlSet\Services\SunshineService'

try {
    if ($Action -eq 'Prepare') {
        $service = Get-Service -Name $serviceName -ErrorAction SilentlyContinue
        $state = @{ Root = $root; HadService = [bool]$service; WasRunning = $false; Files = @() }
        if ($service) {
            $registration = Get-ItemProperty -LiteralPath $serviceKey
            $expected = Join-Path $root 'tools\sunshinesvc.exe'
            if ($registration.ImagePath.Trim('"') -ine $expected) {
                throw 'Choose the existing Sunshine installation directory to upgrade its service.'
            }
            $state.Start = $registration.Start
            $state.Delayed = [int]$registration.DelayedAutoStart
            $state.WasRunning = $service.Status -eq 'Running'
        }
        $backup = Join-Path (Split-Path -Parent $StatePath) 'sunshine-rollback'
        New-Item -ItemType Directory -Path $backup -Force | Out-Null
        # Back up executable payload only. Configuration and pairing keys stay put.
        foreach ($relative in @('sunshine.exe', 'zlib1.dll', 'tools\sunshinesvc.exe',
                'tools\sunshine-wgc-helper.exe', 'tools\sunshine-clipboard-helper.exe')) {
            $source = Join-Path $root $relative
            if (Test-Path -LiteralPath $source -PathType Leaf) {
                $destination = Join-Path $backup $relative
                New-Item -ItemType Directory -Path (Split-Path -Parent $destination) -Force | Out-Null
                Copy-Item -LiteralPath $source -Destination $destination -Force
                $state.Files += $relative
            }
        }
        $state | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $StatePath -Encoding UTF8
        if ($service -and $service.Status -ne 'Stopped') {
            $service.Stop()
            $service.WaitForStatus('Stopped', [TimeSpan]::FromSeconds(60))
        }
        # Handle a manually launched instance too, but never kill by name globally.
        Get-CimInstance Win32_Process | Where-Object {
            $_.Name -in @('sunshine.exe', 'sunshinesvc.exe', 'sunshine-wgc-helper.exe', 'sunshine-clipboard-helper.exe') -and
            $_.ExecutablePath -and $_.ExecutablePath.StartsWith($root + '\', [StringComparison]::OrdinalIgnoreCase)
        } | ForEach-Object {
            Stop-Process -Id $_.ProcessId -Force -ErrorAction Stop
        }
    } elseif (Test-Path -LiteralPath $StatePath) {
        $state = Get-Content -LiteralPath $StatePath -Raw | ConvertFrom-Json
        if ($state.Root -ine $root) { throw 'Upgrade state does not match the installation directory.' }
        if ($state.Completed -or $state.Recovered) { exit 0 }
        if ($Action -eq 'Recover') {
            $service = Get-Service -Name $serviceName -ErrorAction SilentlyContinue
            if ($service -and $service.Status -ne 'Stopped') {
                $service.Stop()
                $service.WaitForStatus('Stopped', [TimeSpan]::FromSeconds(60))
            }
            foreach ($relative in $state.Files) {
                $destination = [IO.Path]::GetFullPath((Join-Path $root $relative))
                if (-not $destination.StartsWith($root + '\', [StringComparison]::OrdinalIgnoreCase)) {
                    throw 'Invalid rollback file path.'
                }
                Copy-Item -LiteralPath (Join-Path (Split-Path -Parent $StatePath) "sunshine-rollback\$relative") -Destination $destination -Force
            }
        }
        if ($state.HadService) {
            $startMode = switch ([int]$state.Start) { 2 { 'Automatic' } 3 { 'Manual' } 4 { 'Disabled' } default { throw 'Unsupported service start mode.' } }
            Set-Service -Name $serviceName -StartupType $startMode
            Set-ItemProperty -LiteralPath $serviceKey -Name DelayedAutoStart -Value ([int]$state.Delayed)
            if ($Action -eq 'Recover' -and $state.WasRunning) { Start-Service $serviceName }
        }
        $state | Add-Member -NotePropertyName $(if ($Action -eq 'Complete') { 'Completed' } else { 'Recovered' }) -NotePropertyValue $true -Force
        $state | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $StatePath -Encoding UTF8
    }
    exit 0
} catch {
    $log = Join-Path $env:TEMP 'Sunshine-upgrade-error.log'
    $message = "$(Get-Date -Format o) $Action failed: $($_.Exception.Message)"
    Add-Content -LiteralPath $log -Value $message -Encoding UTF8
    [Console]::Error.WriteLine($message)
    exit 1
}
