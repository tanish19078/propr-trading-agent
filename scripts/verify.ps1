param(
  [ValidateSet("fast", "full")]
  [string]$Mode = "fast",
  [string]$Preset = "dev",
  [string]$Target = "",
  [int]$Jobs = 4
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
Set-Location $Root

if (Test-Path "C:\msys64\ucrt64\bin") {
  $env:PATH = "C:\msys64\ucrt64\bin;C:\msys64\usr\bin;" + $env:PATH
}

function Invoke-Checked {
  param([string]$Label, [scriptblock]$Cmd)
  Write-Host "==> $Label"
  & $Cmd
  if ($LASTEXITCODE -ne 0) {
    Write-Error "FAILED ($LASTEXITCODE): $Label"
    exit $LASTEXITCODE
  }
}

$BuildDir = if ($Preset -eq "release") { "build-release" } else { "build" }

if (-not (Test-Path (Join-Path $BuildDir "build.ninja"))) {
  Invoke-Checked "cmake --preset $Preset" { cmake --preset $Preset }
}

if ($Target -ne "") {
  Invoke-Checked "cmake --build $BuildDir --target $Target -j $Jobs" {
    cmake --build $BuildDir --target $Target -j $Jobs
  }
} else {
  Invoke-Checked "cmake --build $BuildDir -j $Jobs" {
    cmake --build $BuildDir -j $Jobs
  }
}

Invoke-Checked "ctest ($BuildDir, -j $Jobs)" {
  ctest --test-dir $BuildDir -j $Jobs --timeout 60 --output-on-failure --no-tests=error
}

Invoke-Checked "evals/run_evals.ps1" {
  & (Join-Path $Root "evals\run_evals.ps1")
}

if ($Mode -eq "full") {
  $Agent = Join-Path $Root "$BuildDir\apps\agent\quicktrade_agent.exe"
  $Backtest = Join-Path $Root "$BuildDir\apps\backtest\quicktrade_backtest.exe"

  Invoke-Checked "quicktrade_agent --bench" { & $Agent --bench }
  Invoke-Checked "quicktrade_agent --sim (single-asset)" {
    & $Agent --sim --ticks 3000 --seed 7 --strategy adaptive
  }
  Invoke-Checked "quicktrade_agent --sim (multi-asset BTC,ETH,SOL)" {
    & $Agent --sim --assets BTC,ETH,SOL --ticks 1200 --seed 7 --strategy adaptive
  }

  $TmpCsv = Join-Path ([System.IO.Path]::GetTempPath()) ("quicktrade_verify_" + [System.Guid]::NewGuid().ToString("N") + ".csv")
  try {
    Invoke-Checked "quicktrade_backtest --gen-sample" { & $Backtest --gen-sample 2000 $TmpCsv }
    Invoke-Checked "quicktrade_backtest --compare-all --walk-forward 4" {
      & $Backtest --compare-all --walk-forward 4 --funding-ppm 13 --data $TmpCsv
    }
  } finally {
    Remove-Item -Path $TmpCsv -Force -ErrorAction SilentlyContinue
  }
}

Write-Host "ALL CHECKS PASSED ($Mode / $Preset)"
exit 0
