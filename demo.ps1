# One-command demo: build -> test -> generate market -> backtest -> benchmarks
# -> live pipeline -> charts.
#
# Usage (from PowerShell, in this folder):
#   powershell -ExecutionPolicy Bypass -File .\demo.ps1            # full demo (~1-2 min)
#   powershell -ExecutionPolicy Bypass -File .\demo.ps1 -Quick     # skip the 40 s benchmark
#   powershell -ExecutionPolicy Bypass -File .\demo.ps1 -Sweep     # + research sweep (~2 min)
#   powershell -ExecutionPolicy Bypass -File .\demo.ps1 -Site      # build + open the interactive website
#   add -NoOpen to not open the report image at the end
param([switch]$Quick, [switch]$Sweep, [switch]$Site, [switch]$NoOpen)

Set-Location $PSScriptRoot
$sw = [System.Diagnostics.Stopwatch]::StartNew()
$SiteMode = $Site

function Step([string]$title) { Write-Host "`n=== $title ===" -ForegroundColor Cyan }
function Check([string]$what) {
    if ($LASTEXITCODE -ne 0) { Write-Host "FAILED: $what" -ForegroundColor Red; exit 1 }
}

# Finds a Python that can import numpy + matplotlib.
function Find-Python {
    $candidates = @(
        @('.venv\Scripts\python.exe'),
        @('py', '-3.12'),
        @('py', '-3'),
        @('python'),
        @('python3')
    )
    foreach ($c in $candidates) {
        $exe = $c[0]
        $rest = @()
        if ($c.Length -gt 1) { $rest = $c[1..($c.Length - 1)] }
        try {
            $null = & $exe @rest -c "import numpy, matplotlib" 2>$null
            if ($LASTEXITCODE -eq 0) { return ,$c }
        } catch { }
    }
    return $null
}

if ($SiteMode) {
    $py = Find-Python
    if ($null -eq $py) { Write-Host "Need a Python with numpy + matplotlib (see README)." -ForegroundColor Red; exit 1 }
    $exe = $py[0]
    $rest = @()
    if ($py.Length -gt 1) { $rest = $py[1..($py.Length - 1)] }
    if (-not (Test-Path build\build.ninja)) {
        cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release | Out-Null
        Check "cmake configure"
    }
    cmake --build build
    Check "build"
    Step "Building the interactive site (first run also runs the sweep and benchmarks, ~4 min)"
    & $exe @rest analysis\export_web.py
    Check "export_web"
    Step "Serving docs\ at http://localhost:8000  (Ctrl+C to stop)"
    Start-Process "http://localhost:8000"
    & $exe @rest -m http.server 8000 --bind 127.0.0.1 --directory docs
    exit 0
}

Step "1/6  Build (Release, -O3 -march=native)"
if (-not (Test-Path build\build.ninja)) {
    cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release | Out-Null
    Check "cmake configure"
}
cmake --build build
Check "build"

Step "2/6  Unit tests (differential vs std::map oracle, fuzzing, threads)"
.\build\unit_tests.exe | Select-Object -Last 4
Check "unit tests"

Step "3/6  Generate 10 minutes of synthetic L3 market data"
if (-not (Test-Path data\feed.bin)) {
    .\build\gen_data.exe
    Check "gen_data"
} else {
    Write-Host "data\feed.bin already exists (delete it to regenerate)"
}

Step "4/6  Backtest: market maker vs the simulated exchange"
.\build\backtest.exe
Check "backtest"

if (-not $Quick) {
    Step "5/6  Benchmarks: order book, lock-free queue, core-to-core, parser (~40 s)"
    .\build\bench.exe
    Check "bench"
} else {
    Step "5/6  Benchmarks skipped (-Quick)"
}

Step "6/6  Live pipeline: feed thread -> SPSC -> book + strategy thread"
.\build\live_pipeline.exe
Check "live_pipeline"

$py = Find-Python
if ($null -eq $py) {
    Write-Host "`nNo Python with numpy + matplotlib found; skipping charts." -ForegroundColor Yellow
    Write-Host "Fix: py -3.12 -m venv .venv ; .venv\Scripts\pip install -r analysis\requirements.txt"
} else {
    $exe = $py[0]
    $rest = @()
    if ($py.Length -gt 1) { $rest = $py[1..($py.Length - 1)] }
    Step "Charts (using: $($py -join ' '))"
    & $exe @rest analysis\analyze.py results
    if ($Sweep) {
        Step "Research sweep: ablation, latency study, parameter surface (~2 min)"
        & $exe @rest analysis\sweep.py
    }
}

Write-Host ("`nDone in {0:N0} s. Outputs are in .\results\" -f $sw.Elapsed.TotalSeconds) -ForegroundColor Green
if (-not $NoOpen -and (Test-Path results\report.png)) { Start-Process results\report.png }
