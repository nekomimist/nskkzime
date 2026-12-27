#Requires -Version 5.1
[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidateSet('Install', 'Unregister')][string]$Action,
    [string]$PackageDirectory = (Join-Path $PSScriptRoot '..'),
    [string]$PowerShellPath # Ignored for compatibility with the previous bucket manifest.
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
if ([Environment]::OSVersion.Platform -ne [PlatformID]::Win32NT) { throw 'nskkzime requires Windows.' }
$directory = [IO.Path]::GetFullPath($PackageDirectory)
$installer = Join-Path $directory 'bin/nskkzime_setup.exe'
if (-not (Test-Path -LiteralPath $installer -PathType Leaf)) { throw "Installer not found: $installer" }
$manifest=Get-Content -LiteralPath (Join-Path $directory 'manifest.json') -Raw | ConvertFrom-Json
# Match Scoop's ARM64 detection even in an emulated PowerShell. Native setup
# also checks the real machine type before making changes or requesting UAC.
$arm = ${env:ProgramFiles(Arm)} -or [Runtime.InteropServices.RuntimeInformation]::OSArchitecture -eq 'Arm64'
$valid = if ($arm) {
    $manifest.format_version -eq 9 -and $manifest.architecture -ceq 'arm64' -and
        $manifest.channel -ceq 'release' -and $manifest.installation_profile -ceq 'arm64-release'
} else {
    $manifest.format_version -eq 8 -and $manifest.architecture -ceq 'x64'
}
if (-not $valid -or $manifest.variant -cne 'zenz-cpu') {
    throw 'Scoop requires the native x64 or ARM64 release package for this system.'
}
# Start-Process joins ArgumentList into one Windows command line. File paths
# cannot contain double quotes; quote each path to preserve spaces and Unicode.
$arguments = @('--action', $Action, '--package-directory', ('"' + $directory.TrimEnd('\', '/') + '"'))
$start = @{
    FilePath = $installer; ArgumentList = $arguments
    PassThru = $true; WindowStyle = 'Normal'
}
try { $child = Start-Process @start }
catch { throw "nskkzime $Action could not start. Approve UAC as the same user and retry. $($_.Exception.Message)" }
try {
    # Start-Process -Wait also waits for descendants, including the persistent
    # broker that setup launches. Wait only for the setup process itself.
    $child.WaitForExit()
    if ($child.ExitCode -ne 0) {
        throw "nskkzime $Action failed (exit $($child.ExitCode)). Run bin/nskkzime_setup.exe --action Status from Explorer or a normal terminal; use Recover if a transaction is pending. See %ProgramFiles%/nskkzime/setup.log if present."
    }
} finally { $child.Dispose() }
