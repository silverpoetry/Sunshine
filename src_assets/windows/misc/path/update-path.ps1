<#
.SYNOPSIS
Updates machine PATH without passing its contents through a command shell.
.PARAMETER Action
Adds or removes the Sunshine installation directories.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('add', 'remove')]
    [string]$Action
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'setup-helpers.ps1')

$rootDirectory = Split-Path -Parent $PSScriptRoot
$key = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey(
    'SYSTEM\CurrentControlSet\Control\Session Manager\Environment', $true)
try {
    $currentPath = [string]$key.GetValue('Path', '', [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
    $updatedPath = Get-UpdatedSunshinePath -CurrentPath $currentPath -RootDirectory $rootDirectory -Action $Action
    if ($updatedPath -cne $currentPath) {
        $valueKind = if ($key.GetValueNames() -contains 'Path') {
            $key.GetValueKind('Path')
        } else {
            [Microsoft.Win32.RegistryValueKind]::ExpandString
        }
        $key.SetValue('Path', $updatedPath, $valueKind)
        Write-Output 'Updated Sunshine entries in the machine PATH.'
    } else {
        Write-Output 'Sunshine PATH entries already match the requested state.'
    }
} finally {
    if ($key) { $key.Dispose() }
}
