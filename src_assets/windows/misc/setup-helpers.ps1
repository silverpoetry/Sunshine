function Wait-SetupProcess {
    <#
    .SYNOPSIS
    Waits for a setup command without waiting for descendant process lifetimes.
    .DESCRIPTION
    Start-Process -Wait waits for the entire process tree. Setup commands can
    launch long-lived processes, so wait on the command's process handle instead.
    A timeout terminates only the process tree created for this setup step.
    .PARAMETER Process
    Process returned by Start-Process -PassThru, with its handle retained.
    .PARAMETER TimeoutSeconds
    Maximum command runtime before setup fails with a timeout.
    #>
    [CmdletBinding()]
    param(
        [Parameter(Mandatory = $true)]
        [System.Diagnostics.Process]$Process,
        [ValidateRange(1, 300)]
        [int]$TimeoutSeconds = 30
    )

    if ($Process.WaitForExit($TimeoutSeconds * 1000)) {
        return
    }

    # Do not leave a timed-out firewall or registry command running after rollback.
    $terminator = Start-Process `
        -FilePath (Join-Path $env:SystemRoot 'System32\taskkill.exe') `
        -ArgumentList "/PID $($Process.Id) /T /F" `
        -PassThru -WindowStyle Hidden -ErrorAction Stop
    try {
        if (-not $terminator.WaitForExit(5000)) {
            $terminator.Kill()
        }
    } finally {
        $terminator.Dispose()
    }
    if (-not $Process.WaitForExit(2000)) {
        throw "Setup command PID $($Process.Id) timed out and could not be terminated."
    }
    throw [System.TimeoutException]::new("Setup command PID $($Process.Id) exceeded ${TimeoutSeconds}s.")
}

function Get-UpdatedSunshinePath {
    <#
    .SYNOPSIS
    Adds or removes exact Sunshine PATH entries, preserving all other entries.
    .PARAMETER CurrentPath
    Unexpanded PATH value, including existing quotes and environment variables.
    .PARAMETER RootDirectory
    Installation root containing sunshine.exe and the tools directory.
    .PARAMETER Action
    Whether to add or remove the installation directories.
    #>
    [CmdletBinding()]
    param(
        [AllowEmptyString()]
        [string]$CurrentPath,
        [Parameter(Mandatory = $true)]
        [string]$RootDirectory,
        [ValidateSet('add', 'remove')]
        [string]$Action
    )

    $managedPaths = @($RootDirectory.TrimEnd('\'), (Join-Path $RootDirectory 'tools').TrimEnd('\'))
    $entries = [System.Collections.Generic.List[string]]::new()
    if ($CurrentPath.Length -gt 0) {
        foreach ($entry in $CurrentPath.Split(';')) {
            $normalized = $entry.Trim().Trim('"').TrimEnd('\')
            if ($Action -eq 'add' -or $normalized -notin $managedPaths) {
                $entries.Add($entry)
            }
        }
    }
    if ($Action -eq 'add') {
        foreach ($directory in $managedPaths) {
            $found = $false
            foreach ($entry in $entries) {
                if ($entry.Trim().Trim('"').TrimEnd('\') -ieq $directory) {
                    $found = $true
                    break
                }
            }
            if (-not $found) {
                $entries.Add($directory)
            }
        }
    }
    return [string]::Join(';', $entries)
}
