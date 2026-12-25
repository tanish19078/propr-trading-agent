param(
  [switch]$SelfTest
)

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $PSScriptRoot

function Test-MinGwTlsTrivial {
  param([string]$Root)
  $failures = New-Object System.Collections.Generic.List[string]
  $dirs = @((Join-Path $Root "engine"), (Join-Path $Root "adapters"))
  foreach ($d in $dirs) {
    if (-not (Test-Path $d)) { continue }
    $files = Get-ChildItem -Path $d -Recurse -File | Where-Object { $_.Extension -in @(".h", ".hpp", ".cpp") }
    foreach ($f in $files) {
      $lines = Get-Content -Path $f.FullName
      for ($i = 0; $i -lt $lines.Count; $i++) {
        $line = $lines[$i]
        if ($line -match '^\s*//') { continue }
        if ($line -match '\bthread_local\b') {
          if ($line -match '\bthread_local\s+(const\s+)?(bool|char|int|long|unsigned|std::(u?int\d+_t|size_t)|double|float|void\*)\b') {
            continue
          }
          $start = [Math]::Max(0, $i - 5)
          $end = [Math]::Min($lines.Count - 1, $i + 5)
          $window = ($lines[$start..$end] -join "`n")
          if ($window -notmatch 'is_trivially_destructible_v') {
            $failures.Add("$($f.FullName):$($i + 1): thread_local lacks static_assert(std::is_trivially_destructible_v<...>)")
          }
        }
      }
    }
  }
  return ,$failures
}

function Test-CoreZeroNetworkDeps {
  param([string]$Root)
  $failures = New-Object System.Collections.Generic.List[string]
  $engineDir = Join-Path $Root "engine"
  if (Test-Path $engineDir) {
    $files = Get-ChildItem -Path $engineDir -Recurse -File | Where-Object { $_.Extension -in @(".h", ".hpp", ".cpp") }
    foreach ($f in $files) {
      $hits = Select-String -Path $f.FullName -Pattern '#\s*include\s*[<"](curl/|openssl/|winsock2\.h|ws2tcpip\.h|sys/socket\.h|netdb\.h|arpa/inet\.h)'
      foreach ($h in $hits) {
        $failures.Add("$($f.FullName):$($h.LineNumber): forbidden network include in quicktrade_core")
      }
    }
  }
  $cmake = Join-Path $Root "CMakeLists.txt"
  if (Test-Path $cmake) {
    $text = Get-Content -Path $cmake -Raw
    if ($text -match '(?s)target_link_libraries\s*\(\s*quicktrade_core\b(.*?)\)') {
      $block = $Matches[1]
      if ($block -match '(CURL|OpenSSL|ws2_32|crypt32)') {
        $failures.Add("CMakeLists.txt: quicktrade_core links forbidden network library")
      }
    }
  }
  return ,$failures
}

function Test-StrategyYamlDynamicSizing {
  param([string]$Root)
  $failures = New-Object System.Collections.Generic.List[string]
  $stratDir = Join-Path $Root "config\strategies"
  if (-not (Test-Path $stratDir)) {
    $failures.Add("config/strategies directory missing")
    return $failures
  }
  $files = Get-ChildItem -Path $stratDir -Filter "*.yaml" -File
  if ($files.Count -eq 0) {
    $failures.Add("no strategy YAML files found")
    return $failures
  }
  foreach ($f in $files) {
    $content = Get-Content -Path $f.FullName -Raw
    if ($content -match '(?m)^\s*quantity_nano\s*:\s*([0-9]+)') {
      if ([int64]$Matches[1] -ne 0) {
        $failures.Add("$($f.Name): quantity_nano=$($Matches[1]) (must be 0 for RiskEngine equal-dollar sizing)")
      }
    } else {
      $failures.Add("$($f.Name): missing quantity_nano: 0")
    }
  }
  return ,$failures
}

function Test-CmakeWerrorAndSpdlogAbi {
  param([string]$Root)
  $failures = New-Object System.Collections.Generic.List[string]
  $cmake = Join-Path $Root "CMakeLists.txt"
  if (-not (Test-Path $cmake)) {
    $failures.Add("CMakeLists.txt missing")
    return $failures
  }
  $lines = Get-Content -Path $cmake
  $lastFetchLine = -1
  $werrorLine = -1
  for ($i = 0; $i -lt $lines.Count; $i++) {
    if ($lines[$i] -match 'FetchContent_MakeAvailable') { $lastFetchLine = $i + 1 }
    if ($lines[$i] -match 'add_compile_options\s*\(\s*-Werror\s*\)') { $werrorLine = $i + 1 }
  }
  if ($werrorLine -lt 0) {
    $failures.Add("CMakeLists.txt: add_compile_options(-Werror) not found")
  } elseif ($lastFetchLine -gt $werrorLine) {
    $failures.Add("CMakeLists.txt: FetchContent_MakeAvailable (line $lastFetchLine) appears after -Werror (line $werrorLine)")
  }
  $raw = $lines -join "`n"
  if ($raw -notmatch '(?s)target_link_libraries\s*\(\s*quicktrade_core\b[^)]*PUBLIC[^)]*spdlog::spdlog') {
    $failures.Add("CMakeLists.txt: spdlog::spdlog must remain PUBLIC on quicktrade_core for MinGW DLL ABI")
  }
  return ,$failures
}

function Test-MainnetGuardAndBrandHygiene {
  param([string]$Root)
  $failures = New-Object System.Collections.Generic.List[string]
  $legacyToken = "pro" + "pr"
  $scanPaths = @("engine", "adapters", "apps", "config", "scripts", ".github", "CMakeLists.txt", "Makefile", "AGENTS.md")
  foreach ($rel in $scanPaths) {
    $full = Join-Path $Root $rel
    if (-not (Test-Path $full)) { continue }
    $items = if (Test-Path $full -PathType Container) { Get-ChildItem -Path $full -Recurse -File } else { @(Get-Item $full) }
    foreach ($f in $items) {
      $hits = Select-String -Path $f.FullName -Pattern $legacyToken
      foreach ($h in $hits) {
        $failures.Add("$($f.FullName):$($h.LineNumber): legacy brand token found")
      }
    }
  }
  $hlExec = Join-Path $Root "adapters\hyperliquid\src\hyperliquid_executor.cpp"
  if (Test-Path $hlExec) {
    $t = Get-Content -Path $hlExec -Raw
    if ($t -notmatch 'allow_mainnet') {
      $failures.Add("hyperliquid_executor.cpp: missing allow_mainnet double opt-in check")
    }
  }
  $ctrl = Join-Path $Root "adapters\control\src\session_controller.cpp"
  if (Test-Path $ctrl) {
    $t = Get-Content -Path $ctrl -Raw
    if ($t -notmatch 'allow_mainnet_') {
      $failures.Add("session_controller.cpp: missing allow_mainnet_ double opt-in check")
    }
  }
  return ,$failures
}

function Invoke-EvalSuite {
  param([string]$Root, [string]$Label)
  $checks = @(
    @{ Name = "mingw_tls_trivially_destructible"; Fn = { Test-MinGwTlsTrivial -Root $Root } },
    @{ Name = "core_zero_network_deps";           Fn = { Test-CoreZeroNetworkDeps -Root $Root } },
    @{ Name = "strategy_yaml_dynamic_sizing";     Fn = { Test-StrategyYamlDynamicSizing -Root $Root } },
    @{ Name = "cmake_werror_and_spdlog_abi";      Fn = { Test-CmakeWerrorAndSpdlogAbi -Root $Root } },
    @{ Name = "mainnet_guard_and_brand_hygiene";  Fn = { Test-MainnetGuardAndBrandHygiene -Root $Root } }
  )
  $passed = 0
  Write-Host "=== Eval Suite: $Label ==="
  foreach ($c in $checks) {
    $errs = & $c.Fn
    if ($errs.Count -eq 0) {
      $passed++
      Write-Host "  [PASS] $($c.Name)"
    } else {
      Write-Host "  [FAIL] $($c.Name)"
      foreach ($e in $errs) { Write-Host "         - $e" }
    }
  }
  Write-Host "Score ($Label): $passed / $($checks.Count)"
  return $passed
}

if ($SelfTest) {
  $tmp = Join-Path ([System.IO.Path]::GetTempPath()) ("quicktrade_eval_selftest_" + [System.Guid]::NewGuid().ToString("N"))
  New-Item -ItemType Directory -Path (Join-Path $tmp "engine\src") -Force | Out-Null
  New-Item -ItemType Directory -Path (Join-Path $tmp "config\strategies") -Force | Out-Null
  New-Item -ItemType Directory -Path (Join-Path $tmp "adapters\hyperliquid\src") -Force | Out-Null
  New-Item -ItemType Directory -Path (Join-Path $tmp "adapters\control\src") -Force | Out-Null
  try {
    Set-Content -Path (Join-Path $tmp "engine\src\bad_tls_and_net.cpp") -Value @(
      '#include <curl/curl.h>',
      'thread_local std::string g_bad_cache;'
    )
    Set-Content -Path (Join-Path $tmp "config\strategies\adaptive.yaml") -Value "quantity_nano: 100000"
    Set-Content -Path (Join-Path $tmp "CMakeLists.txt") -Value @(
      'add_compile_options(-Werror)',
      'FetchContent_MakeAvailable(SQLiteCpp)',
      'target_link_libraries(quicktrade_core PRIVATE spdlog::spdlog CURL::libcurl)'
    )
    $legacyFlag = "-D" + "PRO" + "PR_WERROR=ON"
    Set-Content -Path (Join-Path $tmp "Makefile") -Value "FLAGS = $legacyFlag"
    Set-Content -Path (Join-Path $tmp "adapters\hyperliquid\src\hyperliquid_executor.cpp") -Value "// no guard"
    Set-Content -Path (Join-Path $tmp "adapters\control\src\session_controller.cpp") -Value "// no guard"

    $mutatedScore = Invoke-EvalSuite -Root $tmp -Label "Mutated Regressions (expect 0/5)"
    if ($mutatedScore -ne 0) {
      Write-Error "Self-test FAILED: expected 0/5 on broken fixtures, got $mutatedScore/5"
      exit 1
    }
  } finally {
    Remove-Item -Path $tmp -Recurse -Force -ErrorAction SilentlyContinue
  }
}

$liveScore = Invoke-EvalSuite -Root $RepoRoot -Label "Live Repository (expect 5/5)"
if ($liveScore -ne 5) {
  exit 1
}
exit 0
