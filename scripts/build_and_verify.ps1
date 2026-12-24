param(
    [switch]$DeployToGame
)
$ErrorActionPreference = "Stop"

$Root = Split-Path -Parent $PSScriptRoot
$VcVars = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvarsall.bat"
$Cmake = (Get-Command cmake).Source
$Ninja = (Get-Command ninja).Source
$Python = "C:\Python312\python.exe"

function Invoke-Build {
    param([string]$Arch, [string]$BuildDir, [string]$ExtraArgs)
    Write-Host "`n==================== BUILD $Arch ($BuildDir) ====================" -ForegroundColor Cyan
    $cmd = "`"$VcVars`" $Arch >nul && `"$Cmake`" -S `"$Root`" -B `"$BuildDir`" -G Ninja -DCMAKE_MAKE_PROGRAM=`"$Ninja`" -DCMAKE_BUILD_TYPE=Release $ExtraArgs && `"$Cmake`" --build `"$BuildDir`""
    cmd /c $cmd
    if ($LASTEXITCODE -ne 0) { throw "Build failed for $Arch (exit=$LASTEXITCODE)" }
}

$BuildX86 = Join-Path $Root "build-x86"
$BuildX64 = Join-Path $Root "build-x64"

Invoke-Build -Arch "x86" -BuildDir $BuildX86 -ExtraArgs "-DCORONA_MT_BUILD_HOST_RA3=ON"
Invoke-Build -Arch "x64" -BuildDir $BuildX64 -ExtraArgs "-DCORONA_MT_BUILD_HOST_RA3=OFF"

Write-Host "`n==================== RUN x86 TESTS ====================" -ForegroundColor Green
& (Join-Path $BuildX86 "test_corona_core.exe")
if ($LASTEXITCODE -ne 0) { throw "x86 test_corona_core failed" }
& (Join-Path $BuildX86 "test_concurrency_stress.exe")
if ($LASTEXITCODE -ne 0) { throw "x86 test_concurrency_stress failed" }
& (Join-Path $BuildX86 "test_host_safety.exe")
if ($LASTEXITCODE -ne 0) { throw "x86 test_host_safety failed" }
Push-Location $BuildX86
try {
    & (Join-Path $BuildX86 "test_winmm_proxy.exe")
    if ($LASTEXITCODE -ne 0) { throw "x86 test_winmm_proxy failed" }
} finally {
    Pop-Location
}

Write-Host "`n==================== RUN x86 BENCHMARKS (9955HX3D) ====================" -ForegroundColor Magenta
& (Join-Path $BuildX86 "bench_corona_core.exe")
if ($LASTEXITCODE -ne 0) { throw "x86 bench_corona_core failed" }

Write-Host "`n==================== RUN x64 TESTS (Route-B Portability) ====================" -ForegroundColor Green
& (Join-Path $BuildX64 "test_corona_core.exe")
if ($LASTEXITCODE -ne 0) { throw "x64 test_corona_core failed" }
& (Join-Path $BuildX64 "test_concurrency_stress.exe")
if ($LASTEXITCODE -ne 0) { throw "x64 test_concurrency_stress failed" }

Write-Host "`n==================== RUN QUALITY GATE ====================" -ForegroundColor Yellow
& $Python (Join-Path $Root "scripts\quality_gate.py") $BuildX86
if ($LASTEXITCODE -ne 0) { throw "Quality gate failed" }

# Stage clean drop-in deployment bundle
$Dist = Join-Path $Root "dist"
New-Item -ItemType Directory -Force -Path $Dist | Out-Null
Copy-Item -Force (Join-Path $BuildX86 "CoronaMT.dll") $Dist
Copy-Item -Force (Join-Path $BuildX86 "winmm.dll") $Dist
Copy-Item -Force (Join-Path $Root "CoronaMT.ini") $Dist
Write-Host "`n[OK] Staged drop-in bundle in: $Dist" -ForegroundColor Green

if ($DeployToGame) {
    $GameData = "B:\Red Alert 3\Data"
    if (Test-Path (Join-Path $GameData "ra3_1.12.game")) {
        Copy-Item -Force (Join-Path $Dist "CoronaMT.dll") $GameData
        Copy-Item -Force (Join-Path $Dist "winmm.dll") $GameData
        if (-not (Test-Path (Join-Path $GameData "CoronaMT.ini"))) {
            Copy-Item (Join-Path $Dist "CoronaMT.ini") $GameData
        }
        Write-Host "[OK] Deployed drop-in external DLLs to $GameData" -ForegroundColor Green
    } else {
        throw "ra3_1.12.game not found in $GameData"
    }
}
