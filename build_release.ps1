# Build Program.exe (Release, x64) for OPEN_NTVECTOR_NEW.
#
# Every build refreshes the dist\ folder so it is always a complete, directly
# runnable output directory:
#
#   dist\Program.exe          <- the freshly compiled main binary
#   dist\python312.dll        <- runtime (copied in if missing)
#   dist\python3.dll
#   dist\vcruntime140.dll
#   dist\vanilla.mcp          <- MCP script bundle
#   dist\skin_data.json
#   dist\python312\           <- stdlib + site-packages
#
# This script also keeps the packaged output self-consistent:
#   * regenerates the embedded Python compatibility bundle
#     (tools\gen_python_compat_bundle.py) before CMake configure;
#   * refreshes dist\python_compat from the repository python_compat\ (the
#     repository copy is kept; __pycache__ / *.pyc / *.pyo are stripped);
#   * copies the repository scripts\ into dist\scripts (merge/overwrite, user
#     added plugins that are not in the repository are left untouched);
#   * writes dist\SHA256SUMS.txt (one "<sha256>  <path>" line per packaged file,
#     paths relative to dist\ with '/' separators, UTF-8 without BOM, LF endings);
#   * takes the runtime reference directory from -RuntimeSource /
#     $env:VECTOR_RUNTIME_SOURCE (falls back to D:\Program\Vector\VQ\pubfd);
#   * auto-detects the CMake generator before configure: prefers
#     "Visual Studio 18 2026", falls back to "Visual Studio 17 2022".
#
# Usage:
#   .\build_release.ps1                 # build + refresh dist
#   .\build_release.ps1 -RefreshRuntime # also re-copy the runtime files
#   .\build_release.ps1 -RuntimeSource 'D:\path\to\runtime'
#   $env:VECTOR_PYTHON = 'C:\Python312\python.exe'; .\build_release.ps1
#
# Notes:
# * The CMake build tree stays in .\build\ (intermediate files are hundreds of
#   MB); only the finished artifacts are placed in dist\.
# * This machine's environment contains case-duplicate proxy variables
#   (NO_PROXY + no_proxy, HTTPS_PROXY + https_proxy, ...). .NET's
#   ProcessStartInfo.EnvironmentVariables is a case-insensitive dictionary, so
#   MSBuild throws "MSB6001 ... duplicate dictionary key" when it launches
#   CL.exe. The duplicates are removed inside this build process only; the
#   machine environment is left untouched.

param(
    [switch]$RefreshRuntime,
    [string]$RuntimeSource = $env:VECTOR_RUNTIME_SOURCE
)

foreach ($n in @('no_proxy','NO_PROXY','http_proxy','HTTP_PROXY',
                 'https_proxy','HTTPS_PROXY','all_proxy','ALL_PROXY')) {
    try { [System.Environment]::SetEnvironmentVariable($n, $null) } catch { }
}

$ErrorActionPreference = 'Continue'
$root  = $PSScriptRoot
$build = Join-Path $root 'build'
$dist  = Join-Path $root 'dist'

# --- runtime reference directory -------------------------------------------
$defaultRef = 'D:\Program\Vector\VQ\pubfd'   # historical reference deployment
$ref = $RuntimeSource
if (-not $ref) {
    if (Test-Path -LiteralPath $defaultRef) {
        $ref = $defaultRef
        Write-Host "  NOTE: runtime reference = $ref (override with -RuntimeSource or VECTOR_RUNTIME_SOURCE)"
    } else {
        $ref = $defaultRef
        Write-Host "  WARNING: runtime reference not configured and default is missing: $ref"
        Write-Host "           pass -RuntimeSource or set VECTOR_RUNTIME_SOURCE; runtime copies will be skipped"
    }
}

# --- regenerate embedded python_compat bundle ------------------------------
Write-Host '== python compat bundle =='
$genScript = Join-Path $root 'tools\gen_python_compat_bundle.py'
$pyExe  = $null
$pyArgs = @()
if ($env:VECTOR_PYTHON) {
    $pyExe = $env:VECTOR_PYTHON.Trim('"').Trim("'")
} else {
    $pyCmd = Get-Command python -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($pyCmd) {
        $pyExe = $pyCmd.Source
    } else {
        $pyCmd = Get-Command py -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($pyCmd) { $pyExe = $pyCmd.Source }
    }
}
if ($pyExe) {
    if ([System.IO.Path]::GetFileNameWithoutExtension($pyExe) -ieq 'py') { $pyArgs = @('-3') }
    Write-Host "  using interpreter: $pyExe $($pyArgs -join ' ')"
    & $pyExe @pyArgs $genScript
    if ($LASTEXITCODE -ne 0) {
        Write-Host '  python compat bundle generation FAILED'
        exit 1
    }
    Write-Host '  bundle regenerated'
} else {
    Write-Host '  WARNING: no Python interpreter found (checked $env:VECTOR_PYTHON, python, py)'
    Write-Host '           tools\gen_python_compat_bundle.py was NOT run; bundle may be stale'
}

Write-Host '== configure =='
$genHelp = cmake --help 2>&1 | Out-String
if ($LASTEXITCODE -ne 0) {
    Write-Host '  ERROR: cmake is not available (cmake --help failed)'
    exit 1
}
if ($genHelp -match 'Visual Studio 18 2026') {
    $generator = 'Visual Studio 18 2026'
} elseif ($genHelp -match 'Visual Studio 17 2022') {
    $generator = 'Visual Studio 17 2022'
} else {
    Write-Host '  ERROR: no supported CMake generator found (need "Visual Studio 18 2026" or "Visual Studio 17 2022")'
    exit 1
}
Write-Host "  generator: $generator"
cmake -S $root -B $build -G $generator -A x64 -DCMAKE_BUILD_TYPE=Release | Out-Null
if ($LASTEXITCODE -ne 0) { Write-Host 'configure FAILED'; exit 1 }

Write-Host '== build (Release) =='
cmake --build $build --config Release --parallel
if ($LASTEXITCODE -ne 0) { Write-Host 'build FAILED'; exit 1 }

$exe = Join-Path $build 'application\Release\Program.exe'
if (-not (Test-Path $exe)) { Write-Host 'Program.exe not produced'; exit 1 }

# --- refresh dist -----------------------------------------------------------
New-Item -ItemType Directory -Force -Path $dist | Out-Null
Copy-Item $exe (Join-Path $dist 'Program.exe') -Force

$runtimeFiles = @('python312.dll', 'python3.dll', 'vcruntime140.dll', 'vanilla.mcp', 'skin_data.json')
$copied = @()
foreach ($f in $runtimeFiles) {
    $target = Join-Path $dist $f
    if ($RefreshRuntime -or -not (Test-Path $target)) {
        $source = Join-Path $ref $f
        if (Test-Path $source) {
            Copy-Item $source $target -Force
            $copied += $f
        } else {
            Write-Host "  WARNING: runtime file not found: $source"
        }
    }
}

$pyDir = Join-Path $dist 'python312'
if ($RefreshRuntime -or -not (Test-Path $pyDir)) {
    $pySrc = Join-Path $ref 'python312'
    if (Test-Path $pySrc) {
        Copy-Item $pySrc $dist -Recurse -Force
        $copied += 'python312\'
    } else {
        Write-Host "  WARNING: python312 runtime dir not found: $pySrc"
    }
}

# --- refresh dist\python_compat from the repository copy --------------------
$repoCompat = Join-Path $root 'python_compat'
$distCompat = Join-Path $dist 'python_compat'
if (Test-Path -LiteralPath $repoCompat) {
    if (Test-Path -LiteralPath $distCompat) {
        Remove-Item -LiteralPath $distCompat -Recurse -Force
    }
    Copy-Item -LiteralPath $repoCompat -Destination $distCompat -Recurse -Force
    Get-ChildItem -LiteralPath $distCompat -Recurse -Directory -Force |
        Where-Object { $_.Name -eq '__pycache__' } |
        ForEach-Object { Remove-Item -LiteralPath $_.FullName -Recurse -Force }
    Get-ChildItem -LiteralPath $distCompat -Recurse -File -Force |
        Where-Object { $_.Extension.ToLowerInvariant() -in @('.pyc', '.pyo') } |
        ForEach-Object { Remove-Item -LiteralPath $_.FullName -Force }
    Write-Host '  refreshed dist\python_compat'
} else {
    Write-Host "  WARNING: repository python_compat\ not found: $repoCompat"
}

# --- merge repository scripts into dist\scripts -----------------------------
$scriptsSrc = Join-Path $root 'scripts'
if (Test-Path -LiteralPath $scriptsSrc) {
    $scriptsDst = Join-Path $dist 'scripts'
    New-Item -ItemType Directory -Force -Path $scriptsDst | Out-Null
    Get-ChildItem -LiteralPath $scriptsSrc -Force |
        Copy-Item -Destination $scriptsDst -Recurse -Force
    Write-Host '  refreshed dist\scripts'
} else {
    Write-Host "  WARNING: repository scripts\ not found: $scriptsSrc"
}

# --- checksums for the packaged output --------------------------------------
$utf8NoBom = New-Object System.Text.UTF8Encoding($false)
$sumPath = Join-Path $dist 'SHA256SUMS.txt'
$sumLines = New-Object System.Collections.Generic.List[string]
foreach ($file in (Get-ChildItem -LiteralPath $dist -Recurse -File -Force | Sort-Object FullName)) {
    if ($file.FullName -eq $sumPath) { continue }
    $rel = $file.FullName.Substring($dist.Length + 1).Replace('\', '/')
    $hash = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
    $sumLines.Add("$hash  $rel")
}
[System.IO.File]::WriteAllLines($sumPath, $sumLines, $utf8NoBom)
# WriteAllLines uses Environment.NewLine (CRLF on Windows); the manifest must be LF.
$sumText = [System.IO.File]::ReadAllText($sumPath)
[System.IO.File]::WriteAllText($sumPath, ($sumText -replace "`r`n", "`n"), $utf8NoBom)

# --- report -----------------------------------------------------------------
Write-Host ''
Write-Host "OK  built $([math]::Round((Get-Item $exe).Length / 1MB, 2)) MB -> $dist\Program.exe"
if ($copied.Count -gt 0) { Write-Host "    runtime refreshed: $($copied -join ', ')" }
Write-Host "    SHA256SUMS.txt: $($sumLines.Count) file(s)"

$missing = @()
foreach ($f in $runtimeFiles) { if (-not (Test-Path (Join-Path $dist $f))) { $missing += $f } }
if (-not (Test-Path (Join-Path $dist 'python312'))) { $missing += 'python312\' }
if ($missing.Count -gt 0) {
    Write-Host "    MISSING from dist: $($missing -join ', ')"
    Write-Host "    (set -RefreshRuntime, or check the reference path: $ref)"
} else {
    Write-Host '    dist is complete (exe + runtime)'
}

Write-Host ''
Write-Host 'Run it:'
Write-Host "    cd /d `"$dist`" && Program.exe            (normal start)"
Write-Host "    cd /d `"$dist`" && Program.exe --ui-demo  (preview the 3 UI states)"
