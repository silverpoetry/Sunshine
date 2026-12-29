<#
.SYNOPSIS
Runs isolated upgrade lifecycle regressions without touching real services.
#>
$ErrorActionPreference = 'Stop'
$scriptPath = Join-Path $PSScriptRoot '..\..\src_assets\windows\misc\sunshine-upgrade.ps1'
$testRoot = Join-Path ([IO.Path]::GetTempPath()) ('sunshine-upgrade-tests-' + [guid]::NewGuid())
$installation = Join-Path $testRoot 'install'
$stateFile = Join-Path $testRoot 'plugin\state.json'
New-Item -ItemType Directory (Join-Path $installation 'tools'), (Split-Path $stateFile) -Force | Out-Null
Set-Content (Join-Path $installation 'sunshine.exe') 'old-binary'
Set-Content (Join-Path $installation 'tools\sunshinesvc.exe') 'old-service'
$global:upgradeEvents = [Collections.Generic.List[string]]::new()
$global:upgradeHasService = $true
$global:upgradeFailStop = $false
$global:upgradeImagePath = '"' + (Join-Path $installation 'tools\sunshinesvc.exe') + '"'
function Assert-Upgrade($Condition, $Message) { if (-not $Condition) { throw $Message } }
function Get-Service {
    param($Name, $ErrorAction)
    if (-not $global:upgradeHasService) { return $null }
    $fake = [pscustomobject]@{Status='Running'}
    $fake | Add-Member ScriptMethod Stop {
        $global:upgradeEvents.Add('stop')
        if ($global:upgradeFailStop) { throw 'simulated stop failure' }
        $this.Status='Stopped'
    }
    $fake | Add-Member ScriptMethod WaitForStatus { param($Status,$Timeout) $global:upgradeEvents.Add('wait') }
    return $fake
}
function Get-ItemProperty { param($LiteralPath) [pscustomobject]@{ImagePath=$global:upgradeImagePath;Start=2;DelayedAutoStart=1} }
function Get-CimInstance { param($ClassName)
    @([pscustomobject]@{Name='sunshine.exe';ProcessId=111;ExecutablePath=(Join-Path $installation 'sunshine.exe')},
      [pscustomobject]@{Name='sunshine.exe';ProcessId=222;ExecutablePath='C:\unrelated\sunshine.exe'})
}
function Stop-Process { param($Id,[switch]$Force,$ErrorAction) $global:upgradeEvents.Add("kill:$Id") }
function Start-Service { param($Name) $global:upgradeEvents.Add('start') }
function Set-Service { param($Name,$StartupType) $global:upgradeEvents.Add("mode:$StartupType") }
function Set-ItemProperty { param($LiteralPath,$Name,$Value) $global:upgradeEvents.Add("delay:$Value") }

& $scriptPath -Action Prepare -RootDir $installation -StatePath $stateFile
Assert-Upgrade ($LASTEXITCODE -eq 0) 'Prepare failed'
Assert-Upgrade ($global:upgradeEvents.Contains('stop') -and $global:upgradeEvents.Contains('wait')) 'Service was not stopped before extraction'
Assert-Upgrade ($global:upgradeEvents.Contains('kill:111') -and -not $global:upgradeEvents.Contains('kill:222')) 'Process matching escaped installation directory'
Set-Content (Join-Path $installation 'sunshine.exe') 'new-binary'
& $scriptPath -Action Recover -RootDir $installation -StatePath $stateFile
Assert-Upgrade ($LASTEXITCODE -eq 0) 'Recover failed'
Assert-Upgrade ((Get-Content (Join-Path $installation 'sunshine.exe')) -eq 'old-binary') 'Rollback did not restore old binary'
Assert-Upgrade ($global:upgradeEvents.Contains('start')) 'Rollback did not restore connectivity'
& $scriptPath -Action Prepare -RootDir $installation -StatePath $stateFile
Set-Content (Join-Path $installation 'sunshine.exe') 'new-binary'
& $scriptPath -Action Complete -RootDir $installation -StatePath $stateFile
Assert-Upgrade ($LASTEXITCODE -eq 0) 'Complete failed'
Assert-Upgrade ((Get-Content (Join-Path $installation 'sunshine.exe')) -eq 'new-binary') 'Complete replaced the new binary'
Assert-Upgrade ($global:upgradeEvents.Contains('mode:Automatic') -and $global:upgradeEvents.Contains('delay:1')) 'Start mode not preserved'
& $scriptPath -Action Recover -RootDir $installation -StatePath $stateFile
Assert-Upgrade ($LASTEXITCODE -eq 0) 'Post-completion callback failed'
Assert-Upgrade ((Get-Content (Join-Path $installation 'sunshine.exe')) -eq 'new-binary') 'Post-completion callback rolled back a successful install'
$global:upgradeEvents.Clear()
$global:upgradeImagePath='C:\unrelated\sunshinesvc.exe'
& $scriptPath -Action Prepare -RootDir $installation -StatePath (Join-Path $testRoot 'mismatch.json')
Assert-Upgrade ($LASTEXITCODE -eq 1 -and $global:upgradeEvents.Count -eq 0) 'Different installation was not rejected before stopping service'
$global:upgradeHasService=$false
& $scriptPath -Action Prepare -RootDir (Join-Path $testRoot 'fresh') -StatePath (Join-Path $testRoot 'fresh.json')
Assert-Upgrade ($LASTEXITCODE -eq 0 -and -not $global:upgradeEvents.Contains('stop')) 'Fresh installation stopped unrelated service'
Write-Output 'PASS: prepare ordering, scoped process termination, complete, start-mode preservation, rollback, path mismatch, fresh installation'
Write-Output "Isolated fixtures retained at $testRoot"
