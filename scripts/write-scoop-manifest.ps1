#Requires -Version 7.0
[CmdletBinding()]
param([Parameter(Mandatory)][string]$PackageArchive, [Parameter(Mandatory)][string]$Output,
    [string]$Arm64PackageArchive)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$package = & (Join-Path $PSScriptRoot 'package.ps1') -Verify $PackageArchive
if (-not $package.Verified -or $package.FormatVersion -ne 8) { throw 'The native x64 release package (format 8) is required.' }
$release = 'https://github.com/nekomimist/nskkzime/releases/download/v$version/nskkzime-v$version-windows-'
$architectures = [ordered]@{'64bit' = @{url = $release.Replace('$version',$package.Version) + 'x64.zip'; hash = $package.SHA256}}
$updates = [ordered]@{'64bit' = @{url = $release + 'x64.zip'}}
if ($Arm64PackageArchive) {
    $arm = & (Join-Path $PSScriptRoot 'package.ps1') -Arm64 -Verify $Arm64PackageArchive
    if (-not $arm.Verified -or $arm.FormatVersion -ne 9 -or $arm.Version -cne $package.Version -or $arm.Revision -cne $package.Revision) {
        throw 'Both native release packages must have the same version and source revision.'
    }
    $architectures.arm64 = @{url = $release.Replace('$version',$arm.Version) + 'arm64.zip'; hash = $arm.SHA256}
    $updates.arm64 = @{url = $release + 'arm64.zip'}
}
$manifest = [ordered]@{
    version = $package.Version
    description = 'Windows SKK-style Japanese IME with a CPU zenz inference server'
    homepage = 'https://github.com/nekomimist/nskkzime'
    license = 'MIT'
    architecture = $architectures
    extract_to = 'package'
    depends = @('extras/vcredist2022')
    pre_install = "if (`$global) { abort 'Use a per-user Scoop installation; nskkzime manages the machine-wide IME registration for one managing user.' }"
    installer = @{script = 'try { & "$dir\package\tools\scoop.ps1" -Action Install -PackageDirectory "$dir\package" } catch { abort $_.Exception.Message }'}
    uninstaller = @{script = @('if ($cmd -eq ''uninstall'') {', '    try { & "$dir\package\tools\scoop.ps1" -Action Unregister -PackageDirectory "$dir\package" } catch { abort $_.Exception.Message }', '}')}
    bin = @('package\bin\nskkzime_config.exe', 'package\bin\nskkzime_user_dictionary.exe')
    shortcuts = @(@('package\bin\nskkzime_settings.exe', 'nskkzime Settings'), @('package\bin\nskkzime_dictionary_gui.exe', 'nskkzime User Dictionary'))
    notes = @(
        'IME registration uses native setup and requires UAC approval by the same user. PowerShell 7 is optional. Global Scoop installs are unsupported.',
        'On Windows 11 ARM64, unregister any experimental version with its original tools before installing.',
        'Launch from Explorer or a normal terminal; setup rejects packaged or virtualized execution contexts.',
        'Configure a separate SKK dictionary and zenz model from nskkzime Settings. On x64, inference requires AVX2/FMA/F16C/BMI2 support.',
        'Close applications before updating. Restart them or sign out and back in to use the new DLL.',
        'Uninstall unregisters the IME and broker startup, retaining protected program files and user data. See the packaged README for complete removal.',
        'This release is unsigned. See %ProgramFiles%\nskkzime\setup.log for installation results if present.'
    )
    checkver = 'github'
    autoupdate = @{architecture = $updates; hash = @{url = '$url.sha256'}}
}
$path = [IO.Path]::GetFullPath($Output)
[IO.Directory]::CreateDirectory((Split-Path -Parent $path)) | Out-Null
$stream = [IO.File]::Open($path, [IO.FileMode]::CreateNew, [IO.FileAccess]::Write, [IO.FileShare]::None)
try { $bytes = [Text.Encoding]::UTF8.GetBytes(($manifest | ConvertTo-Json -Depth 10) + "`n"); $stream.Write($bytes); $stream.Flush($true) }
finally { $stream.Dispose() }
Get-Item -LiteralPath $path
