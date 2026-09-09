$ErrorActionPreference = "Stop"

$root = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $root

if (Test-Path "C:\Program Files\Microsoft Visual Studio\18\Insiders\Common7\IDE\devenv.exe") {
    $generator = "Visual Studio 18 2026"
} else {
    $generator = "Visual Studio 17 2022"
}

cmake -S . -B build -G $generator -A x64
cmake --build build --config Release

Write-Host ""
Write-Host "Built: $root\build\Release\Router.exe"
