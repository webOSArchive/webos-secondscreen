# Builds secondscreen-sender.exe with the newest Visual Studio that has the
# C++ tools, using the CMake and Ninja that ship with it.
#   .\build.ps1                       # Release, into .\build
#   .\build.ps1 -BuildDir C:\tmp\ssb  # build somewhere else (e.g. off a network share)
param(
    [string]$BuildDir = (Join-Path $PSScriptRoot 'build'),
    [ValidateSet('Release', 'Debug', 'RelWithDebInfo')][string]$Config = 'Release'
)
$ErrorActionPreference = 'Stop'
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) { throw 'Visual Studio Installer not found (vswhere.exe)' }
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'No Visual Studio with the C++ x64 tools found' }
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
$src = $PSScriptRoot
# cmd.exe can't sit in a UNC directory (a network share or VM shared
# folder), and Windows PowerShell 5.1 turns a native tool's stderr into a
# terminating error under 'Stop': run from a local directory, judge by the
# exit code.
$ErrorActionPreference = 'Continue'
Push-Location $env:TEMP
try {
    cmd /c "`"$vcvars`" >nul && cmake -S `"$src`" -B `"$BuildDir`" -G Ninja -DCMAKE_BUILD_TYPE=$Config && cmake --build `"$BuildDir`"" 2>&1 | ForEach-Object { "$_" }
    $rc = $LASTEXITCODE
} finally {
    Pop-Location
}
if ($rc) { throw "build failed ($rc)" }
Write-Host "built $(Join-Path $BuildDir 'secondscreen-sender.exe')"
