$ErrorActionPreference = "Stop"

Set-Location (Split-Path -Parent $MyInvocation.MyCommand.Path)

function Invoke-Step([scriptblock]$step) {
    & $step
    # Native tools do not stop the script by themselves when they fail.
    if ($LASTEXITCODE -ne 0) { throw "Build step failed with exit code $LASTEXITCODE" }
}

# Visual Studio Insiders is selected explicitly; otherwise CMake picks the installed version.
$generator = @()
if (Test-Path "C:\Program Files\Microsoft Visual Studio\18\Insiders\Common7\IDE\devenv.exe") {
    $generator = @("-G", "Visual Studio 18 2026")
}
Invoke-Step { cmake -S . -B build @generator -A x64 }
Invoke-Step { cmake --build build --config Release }
Invoke-Step { ctest --test-dir build -C Release --output-on-failure }

Write-Host ""
Write-Host "Built: $PWD\build\Release\LocalPortBridge.exe"
