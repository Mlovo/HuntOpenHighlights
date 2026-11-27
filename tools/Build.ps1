#requires -Version 5.1
[CmdletBinding()]
param(
    [ValidateSet('Debug','Release')][string]$Configuration = 'Release',
    [switch]$Offline,
    [switch]$SkipTests,
    [switch]$NoPublish,
    # Release signing: -RuntimeOnly stops once artifacts/runtime holds the DLLs, so CI can sign them;
    # -UseExistingRuntime then resumes from those (signed) DLLs instead of rebuilding them.
    [switch]$RuntimeOnly,
    [switch]$UseExistingRuntime
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
if ([Environment]::OSVersion.Platform -ne [PlatformID]::Win32NT) { throw 'The WPF + WGC backend must be built on Windows x64.' }
$Root = Split-Path $PSScriptRoot -Parent
Set-Location $Root
function Invoke-Checked([string]$Exe, [string[]]$Arguments) {
    Write-Host "==> Executing: $Exe $($Arguments -join ' ')"
    & $Exe @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "$Exe $($Arguments -join ' ') exited with $LASTEXITCODE"
    }
}
trap {
    if ($env:GITHUB_ACTIONS -eq 'true') {
        $Detail = ($_ | Out-String).Replace('%', '%25').Replace("`r", '%0D').Replace("`n", '%0A')
        Write-Host "::error title=Windows build::$Detail"
    }
    throw
}
Get-Command dotnet, cmake -ErrorAction Stop | Out-Null
if (!(Test-Path 'bin/MessageBus.dll')) { throw 'The original signed MessageBus.dll is missing from the repository.' }
$ExpectedBus = '64e300997b5796da22ad8baa49e4eb919cdc170157cbe6770279f94508a84650'
if ((Get-FileHash 'bin/MessageBus.dll' -Algorithm SHA256).Hash.ToLowerInvariant() -ne $ExpectedBus) { throw 'The NVIDIA payload hash changed. Review the binary before updating the pin.' }
$Signature = Get-AuthenticodeSignature 'bin/MessageBus.dll'
if ($Signature.Status -ne 'Valid' -or $Signature.SignerCertificate.Subject -notmatch 'NVIDIA Corporation') {
    throw "MessageBus.dll signature check failed: $($Signature.Status). No unsigned replacement will be embedded."
}
$Runtime = Join-Path $Root 'artifacts/runtime'
if ($UseExistingRuntime) {
    if (!(Test-Path (Join-Path $Runtime 'HuntReplay.Media.dll'))) { throw 'No runtime to reuse. Run Build.ps1 -RuntimeOnly first.' }
} else {
    # vcpkg builds FFmpeg from source with MSVC (native/vcpkg.json), pinned to the builtin-baseline commit.
    # Built packages are cached (VCPKG_DEFAULT_BINARY_CACHE, else %LOCALAPPDATA%/vcpkg/archives); only the first build is slow.
    $Vcpkg = Join-Path $Root '.cache/vcpkg'
    if ($env:VCPKG_DEFAULT_BINARY_CACHE) { New-Item $env:VCPKG_DEFAULT_BINARY_CACHE -ItemType Directory -Force | Out-Null }
    $Baseline = (Get-Content 'native/vcpkg.json' -Raw | ConvertFrom-Json).'builtin-baseline'
    if (!(Test-Path (Join-Path $Vcpkg '.git'))) {
        if ($Offline) { throw "Offline: clone https://github.com/microsoft/vcpkg into $Vcpkg first." }
        Invoke-Checked 'git' @('clone','--quiet','https://github.com/microsoft/vcpkg',$Vcpkg)
    }
    # --quiet: no stderr, which Windows PowerShell would turn into a terminating error here.
    & git -C $Vcpkg rev-parse --quiet --verify "$Baseline^{commit}" | Out-Null
    if ($LASTEXITCODE -ne 0) {
        if ($Offline) { throw "Offline: vcpkg commit $Baseline is missing in $Vcpkg." }
        Invoke-Checked 'git' @('-C',$Vcpkg,'fetch','--quiet','origin')
    }
    Invoke-Checked 'git' @('-C',$Vcpkg,'-c','advice.detachedHead=false','checkout','--quiet',$Baseline)
    if (!(Test-Path (Join-Path $Vcpkg 'vcpkg.exe'))) { Invoke-Checked (Join-Path $Vcpkg 'bootstrap-vcpkg.bat') @('-disableMetrics') }
    # A build tree configured without the vcpkg toolchain cannot switch to it; start that one over.
    $Cache = 'artifacts/native/CMakeCache.txt'
    if ((Test-Path $Cache) -and !(Select-String -LiteralPath $Cache -Pattern 'vcpkg.cmake' -SimpleMatch -Quiet)) {
        Remove-Item -LiteralPath 'artifacts/native' -Recurse -Force
    }
    # Without -G, CMake reuses the generator of an existing build tree or picks the newest Visual Studio installed.
    Invoke-Checked 'cmake' @('-S','native','-B','artifacts/native','-A','x64',"-DCMAKE_TOOLCHAIN_FILE=$Vcpkg/scripts/buildsystems/vcpkg.cmake")
    Invoke-Checked 'cmake' @('--build','artifacts/native','--config',$Configuration,'--parallel')
    if (Test-Path $Runtime) { Remove-Item -LiteralPath $Runtime -Recurse -Force }
    New-Item $Runtime -ItemType Directory -Force | Out-Null
    Copy-Item "artifacts/native/$Configuration/HuntReplay.Media.dll" $Runtime
}
if ($RuntimeOnly) {
    Write-Host "Native runtime ready for signing: $Runtime"
    exit 0
}
# Hashed after any signing, because a signature changes the file.
$Manifest = Get-ChildItem $Runtime -Filter '*.dll' | Sort-Object Name | ForEach-Object {
    "{0}  {1}" -f (Get-FileHash $_.FullName -Algorithm SHA256).Hash.ToLowerInvariant(), $_.Name
}
# ASCII without BOM. This manifest and every DLL are embedded resources, not sidecar dependencies.
$Manifest | Set-Content (Join-Path $Runtime 'native.sha256') -Encoding Ascii
Invoke-Checked 'dotnet' @('build','src/HuntReplay.App','--configuration',$Configuration)
# Tests run against the runtime built above, never a previous build's DLL.
if (!$SkipTests) {
    Invoke-Checked 'dotnet' @('run','--project','tests/HuntReplay.Tests','--configuration',$Configuration)
    Invoke-Checked 'dotnet' @('run','--project','tests/HuntReplay.WindowsTests','--configuration',$Configuration)
    Invoke-Checked 'dotnet' @('run','--project','tests/HuntReplay.E2ETests','--configuration',$Configuration)
}
if ($NoPublish) {
    Write-Host 'Build complete (no portable executable requested).'
    exit 0
}
$Publish = Join-Path $Root 'artifacts/publish'
New-Item $Publish -ItemType Directory -Force | Out-Null
# Single-file, self-contained and compression settings live in HuntReplay.App.csproj.
Invoke-Checked 'dotnet' @('publish','src/HuntReplay.App','--configuration',$Configuration,'-p:DebugType=embedded','--output',$Publish)
Copy-Item 'LICENSE','THIRD_PARTY_NOTICES.md' $Publish
$Licenses = Join-Path $Publish 'licenses'
New-Item $Licenses -ItemType Directory -Force | Out-Null
Copy-Item 'licenses/*' $Licenses
# FFmpeg and its codec libraries are linked into HuntReplay.Media.dll; ship each one's license text.
Get-ChildItem 'artifacts/native/vcpkg_installed/x64-windows-static/share' -Directory | ForEach-Object {
    $Copyright = Join-Path $_.FullName 'copyright'
    if (Test-Path $Copyright) { Copy-Item $Copyright (Join-Path $Licenses "$($_.Name).txt") }
}
$Exe = Join-Path $Publish 'HuntReplayStudio.exe'
(Get-FileHash $Exe -Algorithm SHA256).Hash.ToLowerInvariant() + '  HuntReplayStudio.exe' | Set-Content (Join-Path $Publish 'SHA256SUMS.txt') -Encoding Ascii
Write-Host "`nPortable self-contained executable: $Exe" -ForegroundColor Green
Write-Host 'No OBS, Python, FFmpeg executable, VC++ redistributable or .NET installation is needed on the target PC.'
Write-Host 'This build is unsigned unless YOU sign it. Test it on real hardware and complete the third-party redistribution checks before release.'
