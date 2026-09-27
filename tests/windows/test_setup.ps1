<#
.SYNOPSIS
Tests installer helpers without modifying services, firewall rules, or registry.
.PARAMETER RepositoryRoot
Source checkout containing the installer scripts.
.PARAMETER WorkDirectory
Scratch directory for short-lived child process fixtures.
#>
[CmdletBinding()]
param(
    [string]$RepositoryRoot,
    [Parameter(Mandatory = $true)]
    [string]$WorkDirectory
)
$ErrorActionPreference = 'Stop'
$script:Passed = 0
if (-not $RepositoryRoot) {
    $RepositoryRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
}

function Assert-SetupTest {
    param([bool]$Condition, [string]$Name)
    if (-not $Condition) { throw "FAILED: $Name" }
    $script:Passed++
    Write-Output "PASS: $Name"
}

. (Join-Path $RepositoryRoot 'src_assets\windows\misc\setup-helpers.ps1')
$root = 'C:\Program Files\Sunshine'
$unusual = '%SystemRoot%\system32;C:\Tools!\bin;C:\Program Files\PowerShell\7";C:\Other'
$added = Get-UpdatedSunshinePath -CurrentPath $unusual -RootDirectory $root -Action add
Assert-SetupTest ($added -ceq "$unusual;$root;$root\tools") 'Preserves quotes, exclamation marks and unexpanded variables'
Assert-SetupTest ((Get-UpdatedSunshinePath -CurrentPath $added -RootDirectory $root -Action add) -ceq $added) 'Adding PATH entries is idempotent'
Assert-SetupTest ((Get-UpdatedSunshinePath -CurrentPath $added -RootDirectory $root -Action remove) -ceq $unusual) 'Removing PATH entries preserves all unrelated bytes'
Assert-SetupTest ((Get-UpdatedSunshinePath -CurrentPath $unusual -RootDirectory $root -Action remove) -ceq $unusual) 'Removing absent entries is a successful no-op'
$quoted = '"C:\PROGRAM FILES\SUNSHINE\";C:\Program Files\Sunshine\tools'
Assert-SetupTest ((Get-UpdatedSunshinePath -CurrentPath $quoted -RootDirectory $root -Action add) -ceq $quoted) 'Recognizes existing quoted, case-insensitive paths'
$similar = 'C:\Program Files\SunshineBackup;C:\Program Files\Sunshine\tools-old'
Assert-SetupTest ((Get-UpdatedSunshinePath -CurrentPath $similar -RootDirectory $root -Action remove) -ceq $similar) 'Never removes prefix-matching unrelated directories'
Assert-SetupTest ((Get-UpdatedSunshinePath -CurrentPath '' -RootDirectory $root -Action add) -ceq "$root;$root\tools") 'Handles initially empty PATH'

$setupPath = Join-Path $RepositoryRoot 'src_assets\windows\misc\sunshine-setup.ps1'
$tokens = $null
$errors = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile($setupPath, [ref]$tokens, [ref]$errors)
Assert-SetupTest ($errors.Count -eq 0) 'Main setup script parses successfully'
$functionAst = $ast.Find({ param($node) $node -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq 'Invoke-ScriptIfExist' }, $true)
. ([scriptblock]::Create($functionAst.Extent.Text))
function Write-LogMessage { param($Message, $Level, $Color) }

New-Item -ItemType Directory -Path $WorkDirectory -Force | Out-Null
$successCommand = Join-Path $WorkDirectory 'success.cmd'
$failureCommand = Join-Path $WorkDirectory 'failure.cmd'
[IO.File]::WriteAllText($successCommand, "@echo off`r`necho setup test output`r`nexit /b 0`r`n")
[IO.File]::WriteAllText($failureCommand, "@echo off`r`necho setup test failure 1>&2`r`nexit /b 7`r`n")
Assert-SetupTest ((Invoke-ScriptIfExist -ScriptPath $successCommand -Required) -eq 0) 'Required successful command completes'
$rejected = $false
try { Invoke-ScriptIfExist -ScriptPath $failureCommand -Required | Out-Null } catch { $rejected = $_.Exception.Message -match 'code 7' }
Assert-SetupTest $rejected 'Nonzero child status fails setup'
$rejected = $false
try { Invoke-ScriptIfExist -ScriptPath (Join-Path $WorkDirectory 'missing.cmd') -Required | Out-Null } catch { $rejected = $_.Exception.Message -match 'Required setup script is missing' }
Assert-SetupTest $rejected 'Missing required service script fails setup'

$descendantScript = Join-Path $WorkDirectory 'spawn-child.ps1'
$descendantIdFile = Join-Path $WorkDirectory 'child-pid.txt'
[IO.File]::WriteAllText($descendantScript, @'
param([string]$IdFile)
$child = Start-Process -FilePath "$env:SystemRoot\System32\ping.exe" -ArgumentList '-n 6 127.0.0.1' -PassThru -WindowStyle Hidden
[IO.File]::WriteAllText($IdFile, [string]$child.Id)
'@)
$launcher = Start-Process -FilePath (Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe') -ArgumentList "-NoProfile -NonInteractive -File `"$descendantScript`" -IdFile `"$descendantIdFile`"" -PassThru -WindowStyle Hidden
$null = $launcher.Handle
Wait-SetupProcess -Process $launcher
$childId = [int][IO.File]::ReadAllText($descendantIdFile)
$child = Get-Process -Id $childId -ErrorAction SilentlyContinue
$returnedBeforeChild = $null -ne $child -and -not $child.HasExited
if ($child) {
    Wait-SetupProcess -Process $child -TimeoutSeconds 10
    $child.Dispose()
}
$launcher.Dispose()
Assert-SetupTest $returnedBeforeChild 'Returns when command exits while its descendant is still alive'

$timeoutCommand = Start-Process -FilePath $env:ComSpec -ArgumentList '/d /c ping.exe -n 12 127.0.0.1 >nul' -PassThru -WindowStyle Hidden
$null = $timeoutCommand.Handle
$timedOut = $false
try {
    Wait-SetupProcess -Process $timeoutCommand -TimeoutSeconds 1
} catch [System.TimeoutException] {
    $timedOut = $true
}
Assert-SetupTest ($timedOut -and $timeoutCommand.HasExited) 'Hung setup process is terminated and timeout propagates'
$timeoutCommand.Dispose()

[xml]$wix = Get-Content (Join-Path $RepositoryRoot 'cmake\packaging\wix_resources\sunshine-installer.wxs') -Raw
$ns = [Xml.XmlNamespaceManager]::new($wix.NameTable)
$ns.AddNamespace('w', 'http://wixtoolset.org/schemas/v4/wxs')
$actions = @($wix.SelectNodes('//w:CustomAction[starts-with(@Id,"CA_SunshineInstall")]', $ns))
Assert-SetupTest ($actions.Count -eq 2 -and @($actions | Where-Object { $_.Return -ne 'check' }).Count -eq 0) 'Both MSI install actions require successful setup'
$schedules = @($wix.SelectNodes('//w:InstallExecuteSequence/w:Custom[starts-with(@Action,"CA_SunshineInstall")]', $ns))
Assert-SetupTest ($schedules.Count -eq 2 -and @($schedules | Where-Object { $_.Condition -match '\bInstalled\b' -or $_.Condition -notmatch 'REMOVE' }).Count -eq 0) 'MSI repair schedules setup and uninstall does not'

Write-Output "All $script:Passed installer regression tests passed."
