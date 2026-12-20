[CmdletBinding()]
param(
    [switch]$SkipAsan,
    [switch]$SkipBenchmarks,
    [switch]$RunClangTidy,
    [string]$VcpkgRoot = $(if ($env:VCPKG_ROOT) { $env:VCPKG_ROOT } else { "C:\vcpkg" }),
    [string]$VcvarsPath = $(
        $candidates = @(
            "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
            "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat",
            "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
        )
        ($candidates | Where-Object { Test-Path $_ } | Select-Object -First 1)
    )
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent $PSScriptRoot
Push-Location $repoRoot

try {
    Write-Host "=== [1/4] Checking clang-format ===" -ForegroundColor Cyan
    $clangFormat = Get-Command clang-format -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Source
    if (-not $clangFormat) {
        $cfCandidates = @(
            "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\Llvm\x64\bin\clang-format.exe",
            "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\Llvm\x64\bin\clang-format.exe"
        )
        $clangFormat = $cfCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1
    }
    if (-not (Test-Path $clangFormat)) {
        throw "clang-format.exe not found."
    }

    $sourceFiles = Get-ChildItem -Path apps,include,server,src,tests -Include *.hpp,*.cpp -Recurse
    foreach ($f in $sourceFiles) {
        & $clangFormat --dry-run --Werror $f.FullName
        if ($LASTEXITCODE -ne 0) {
            throw "clang-format violation in $($f.FullName)"
        }
    }
    Write-Host "clang-format: OK ($($sourceFiles.Count) files checked)" -ForegroundColor Green

    function Get-ConfigureArgs([string]$PresetName) {
        $cachePath = Join-Path $repoRoot "build\$PresetName\CMakeCache.txt"
        if (Test-Path $cachePath) {
            $cacheText = Get-Content $cachePath -Raw -ErrorAction SilentlyContinue
            if ($cacheText -match "spdlog_DIR:PATH=spdlog_DIR-NOTFOUND") {
                return "--fresh"
            }
        }
        return ""
    }

    Write-Host "`n=== [2/4] Building & Testing windows-msvc-release-lto ===" -ForegroundColor Cyan
    $relExtra = Get-ConfigureArgs "windows-msvc-release-lto"
    $relCmd = "`"$VcvarsPath`" && set `"VCPKG_ROOT=$VcpkgRoot`" && cmake --preset windows-msvc-release-lto $relExtra && cmake --build --preset windows-msvc-release-lto && ctest --preset windows-msvc-release-lto --no-tests=error --output-on-failure"
    cmd /c $relCmd
    if ($LASTEXITCODE -ne 0) {
        throw "Release LTO build or tests failed (exit $LASTEXITCODE)."
    }

    if (-not $SkipAsan) {
        Write-Host "`n=== [3/4] Building & Testing windows-asan (AddressSanitizer) ===" -ForegroundColor Cyan
        $asanExtra = Get-ConfigureArgs "windows-asan"
        $asanCmd = "`"$VcvarsPath`" && set `"VCPKG_ROOT=$VcpkgRoot`" && cmake --preset windows-asan $asanExtra && cmake --build --preset windows-asan && ctest --preset windows-asan --no-tests=error --output-on-failure"
        cmd /c $asanCmd
        if ($LASTEXITCODE -ne 0) {
            throw "AddressSanitizer build or tests failed (exit $LASTEXITCODE)."
        }
    } else {
        Write-Host "`n=== [3/4] Skipping windows-asan (-SkipAsan) ===" -ForegroundColor Yellow
    }

    if (-not $SkipBenchmarks) {
        Write-Host "`n=== [4/4] Running Micro-Benchmarks ===" -ForegroundColor Cyan
        & ".\build\windows-msvc-release-lto\tests\rp_benchmarks.exe" --benchmark_min_time=0.1s
        if ($LASTEXITCODE -ne 0) {
            throw "Benchmarks failed (exit $LASTEXITCODE)."
        }
    } else {
        Write-Host "`n=== [4/4] Skipping Micro-Benchmarks (-SkipBenchmarks) ===" -ForegroundColor Yellow
    }

    if ($RunClangTidy) {
        Write-Host "`n=== [Optional] Running clang-tidy ===" -ForegroundColor Cyan
        $clangTidy = "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\Llvm\x64\bin\clang-tidy.exe"
        if (-not (Test-Path $clangTidy)) {
            throw "clang-tidy.exe not found."
        }
        $cppFiles = Get-ChildItem -Path src,apps -Include *.cpp -Recurse
        foreach ($f in $cppFiles) {
            & $clangTidy -p .\build\windows-msvc-release-lto $f.FullName
        }
    }

    Write-Host "`nAll RemotePlay local verification gates PASSED." -ForegroundColor Green
} finally {
    Pop-Location
}
