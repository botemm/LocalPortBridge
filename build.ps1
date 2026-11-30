# Builds LocalPortBridge.sln with the installed Visual Studio and runs the tests.
#   .\build.ps1                  Release build
#   .\build.ps1 -Configuration Debug
param(
    [ValidateSet("Release", "Debug")]
    [string]$Configuration = "Release"
)
$ErrorActionPreference = "Stop"
Set-Location (Split-Path -Parent $MyInvocation.MyCommand.Path)

$vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere)) { throw "Visual Studio is not installed." }
# -prerelease also finds Visual Studio Insiders.
$msbuild = & $vswhere -latest -prerelease -products * `
    -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
    -find "MSBuild\**\Bin\MSBuild.exe" | Select-Object -First 1
if (-not $msbuild) { throw "Install the 'Desktop development with C++' workload in Visual Studio." }

function Invoke-Step([scriptblock]$step) {
    & $step
    # Native tools do not stop the script by themselves when they fail.
    if ($LASTEXITCODE -ne 0) { throw "Build step failed with exit code $LASTEXITCODE" }
}

Invoke-Step { & $msbuild LocalPortBridge.sln -t:restore -p:RestorePackagesConfig=true -nologo -v:minimal }
Invoke-Step { & $msbuild LocalPortBridge.sln -p:Configuration=$Configuration -p:Platform=x64 -m -nologo -v:minimal }
Invoke-Step { & ".\bin\x64\$Configuration\bridge_tests.exe" }

Write-Host ""
Write-Host "Built: $PWD\bin\x64\$Configuration\LocalPortBridge.exe"
