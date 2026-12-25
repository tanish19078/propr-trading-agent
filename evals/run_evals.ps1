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
    $files = @(Get-ChildItem -Path $d -Recurse -File | Where-Object { $_.Extension -in @(".h", ".hpp", ".cpp") })
    foreach ($f in $files) {
      $lines = @(Get-Content -Path $f.FullName)
      if ($lines.Count -eq 0) { continue }
      for ($i = 0; $i -lt $lines.Count; $i++) {
        $line = [string]$lines[$i]
        if ($line -match '^\s*//') { continue }
        if ($line -match '\bthread_local\b') {
          if ($line -match '\bthread_local\s+(?:const\s+)?(?:bool|char|int|long|unsigned|std::(?:u?int\d+_t|size_t)|double|float)\b' -or
              $line -match '\bthread_local\s+(?:const\s+)?void\s*\*') {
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
    $files = @(Get-ChildItem -Path $engineDir -Recurse -File | Where-Object { $_.Extension -in @(".h", ".hpp", ".cpp") })
    foreach ($f in $files) {
      $hits = @(Select-String -Path $f.FullName -Pattern '#\s*include\s*[<"](curl/|openssl/|winsock2\.h|ws2tcpip\.h|sys/socket\.h|netdb\.h|arpa/inet\.h)')
      foreach ($h in $hits) {
        $failures.Add("$($f.FullName):$($h.LineNumber): forbidden network include in quicktrade_core")
      }
    }
  }
  $cmake = Join-Path $Root "CMakeLists.txt"
  if (Test-Path $cmake) {
    $text = Get-Content -Path $cmake -Raw
    $matches = [regex]::Matches($text, '(?s)target_link_libraries\s*\(\s*quicktrade_core\b(.*?)\)')
    foreach ($m in $matches) {
      if ($m.Groups[1].Value -match '(CURL|OpenSSL|ws2_32|crypt32)') {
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
    return ,$failures
  }
  $files = @(Get-ChildItem -Path $stratDir -Filter "*.yaml" -File)
  if ($files.Count -eq 0) {
    $failures.Add("no strategy YAML files found")
    return ,$failures
  }
  foreach ($f in $files) {
    $content = Get-Content -Path $f.FullName -Raw
    if ($content -notmatch '(?m)^\s*quantity_nano\s*:\s*0(?:\s|#|$)') {
      $failures.Add("$($f.Name): must define quantity_nano: 0 for RiskEngine equal-dollar sizing")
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
    return ,$failures
  }
  $lines = @(Get-Content -Path $cmake)
  $lastFetchLine = -1
  $werrorLine = -1
  for ($i = 0; $i -lt $lines.Count; $i++) {
    $ln = [string]$lines[$i]
    if ($ln -match 'FetchContent_MakeAvailable') { $lastFetchLine = $i + 1 }
    if ($ln -match 'add_compile_options\s*\(\s*-Werror\s*\)') { $werrorLine = $i + 1 }
  }
  if ($werrorLine -lt 0) {
    $failures.Add("CMakeLists.txt: add_compile_options(-Werror) not found")
  } elseif ($lastFetchLine -gt $werrorLine) {
    $failures.Add("CMakeLists.txt: FetchContent_MakeAvailable (line $lastFetchLine) appears after -Werror (line $werrorLine)")
  }
  $raw = $lines -join "`n"
  $spdlogPublic = $false
  $matches = [regex]::Matches($raw, '(?s)target_link_libraries\s*\(\s*quicktrade_core\b(.*?)\)')
  foreach ($m in $matches) {
    $tokens = @($m.Groups[1].Value -split '\s+' | Where-Object { $_ -ne '' })
    $vis = ""
    foreach ($tok in $tokens) {
      if ($tok -in @("PUBLIC", "PRIVATE", "INTERFACE")) {
        $vis = $tok
      } elseif ($tok -eq "spdlog::spdlog" -and $vis -eq "PUBLIC") {
        $spdlogPublic = $true
      }
    }
  }
  if (-not $spdlogPublic) {
    $failures.Add("CMakeLists.txt: spdlog::spdlog must remain PUBLIC on quicktrade_core for MinGW DLL ABI")
  }
  return ,$failures
}

function Test-MainnetGuardAndBrandHygiene {
  param([string]$Root)
  $failures = New-Object System.Collections.Generic.List[string]
  $legacyBase = "pro" + "pr"
  $legacyPattern = "(?i)(?:(?<![A-Za-z0-9])$legacyBase(?![A-Za-z0-9])|-D$legacyBase|${legacyBase}_)"
  $scanPaths = @("engine", "adapters", "apps", "config", "scripts", ".github", "CMakeLists.txt", "Makefile", "AGENTS.md")
  foreach ($rel in $scanPaths) {
    $full = Join-Path $Root $rel
    if (-not (Test-Path $full)) { continue }
    $items = if (Test-Path $full -PathType Container) { @(Get-ChildItem -Path $full -Recurse -File) } else { @(Get-Item $full) }
    foreach ($f in $items) {
      $hits = @(Select-String -Path $f.FullName -Pattern $legacyPattern)
      foreach ($h in $hits) {
        $failures.Add("$($f.FullName):$($h.LineNumber): legacy brand token found")
      }
    }
  }
  $hlExec = Join-Path $Root "adapters\hyperliquid\src\hyperliquid_executor.cpp"
  if (-not (Test-Path $hlExec)) {
    $failures.Add("hyperliquid_executor.cpp missing")
  } else {
    $t = Get-Content -Path $hlExec -Raw
    if ($t -notmatch 'mainnet\s*&&\s*!.*allow_mainnet') {
      $failures.Add("hyperliquid_executor.cpp: missing mainnet && !allow_mainnet double opt-in guard")
    }
  }
  $ctrl = Join-Path $Root "adapters\control\src\session_controller.cpp"
  if (-not (Test-Path $ctrl)) {
    $failures.Add("session_controller.cpp missing")
  } else {
    $t = Get-Content -Path $ctrl -Raw
    if ($t -notmatch 'mainnet\s*&&\s*!allow_mainnet_') {
      $failures.Add("session_controller.cpp: missing mainnet && !allow_mainnet_ double opt-in guard")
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
    # Single-line file deliberately tests PS 5.1 scalar Get-Content edge case
    Set-Content -Path (Join-Path $tmp "engine\src\bad_tls.cpp") -Value 'thread_local std::string g_bad_cache;'
    Set-Content -Path (Join-Path $tmp "engine\src\bad_net.cpp") -Value '#include <curl/curl.h>'
    Set-Content -Path (Join-Path $tmp "config\strategies\adaptive.yaml") -Value "quantity_nano: 0.5"
    # Deliberately keeps PUBLIC quicktrade_iface while moving spdlog::spdlog to PRIVATE + second block with ws2_32
    Set-Content -Path (Join-Path $tmp "CMakeLists.txt") -Value @(
      'add_compile_options(-Werror)',
      'FetchContent_MakeAvailable(SQLiteCpp)',
      'target_link_libraries(quicktrade_core PUBLIC quicktrade_iface PRIVATE spdlog::spdlog)',
      'target_link_libraries(quicktrade_core PRIVATE ws2_32)'
    )
    $legacyFlag = "-D" + "PRO" + "PR_WERROR=ON"
    Set-Content -Path (Join-Path $tmp "Makefile") -Value "FLAGS = $legacyFlag"
    Set-Content -Path (Join-Path $tmp "adapters\hyperliquid\src\hyperliquid_executor.cpp") -Value "bool allow_mainnet = false;"
    Set-Content -Path (Join-Path $tmp "adapters\control\src\session_controller.cpp") -Value "bool allow_mainnet_ = false;"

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
