<#
.SYNOPSIS
    Build the packaged DXVK d3d11 and dxgi DLLs. Does nothing when they are of the checked-out commit.
#>
$ErrorActionPreference = 'Stop'

$RepoRoot = Split-Path -Parent $PSScriptRoot
$DxvkSrc  = Join-Path $RepoRoot 'extern\dxvk'
$BuildDir = Join-Path $DxvkSrc 'build'
$D3d11Dll = Join-Path $BuildDir 'src\d3d11\dxvk_d3d11.dll'
$DxgiDll  = Join-Path $BuildDir 'src\dxgi\dxvk_dxgi.dll'
$Stamp    = Join-Path $BuildDir '.cs-dxvk-sha'

function Stop-Build([string]$Message) { Write-Error "[build-dxvk] $Message"; exit 1 }

foreach ($file in 'meson.build', 'include\vulkan\include\vulkan\vulkan.h') {
    if (-not (Test-Path (Join-Path $DxvkSrc $file))) {
        Stop-Build "extern/dxvk has no $file; run: git submodule update --init --recursive extern/dxvk"
    }
}

$sha = & git -C $DxvkSrc rev-parse HEAD
if ($LASTEXITCODE -ne 0) { Stop-Build "could not resolve the extern/dxvk revision" }
$short = $sha.Substring(0, 8)
$changes = & git -C $DxvkSrc status --porcelain --untracked-files=no --ignore-submodules=none
if ($LASTEXITCODE -ne 0) { Stop-Build "could not read the state of extern/dxvk" }

$options = '--buildtype', 'release', '-Db_ndebug=true', '-Denable_d3d8=false', '-Denable_d3d9=false', '-Denable_d3d10=false'
$buildKey = "$sha $options"

# A changed tree always goes to Ninja, which finds what to rebuild.
if (-not $changes -and (Test-Path $D3d11Dll) -and (Test-Path $DxgiDll) -and (Test-Path $Stamp) -and ((Get-Content $Stamp -Raw).Trim() -eq $buildKey)) {
    Write-Host "[build-dxvk] DXVK d3d11+dxgi up to date ($short) - skipping"
    exit 0
}

$meson = (Get-Command meson -ErrorAction SilentlyContinue).Source
if (-not $meson) {
    $python = (Get-Command python -ErrorAction SilentlyContinue).Source
    if ($python) {
        $pythonScripts = (& $python -c "import sysconfig; print(sysconfig.get_path('scripts'))" 2>$null)
        if ($LASTEXITCODE -eq 0 -and $pythonScripts -and (Test-Path $pythonScripts)) {
            $env:Path = "$pythonScripts;$env:Path"
            $meson = (Get-Command meson -ErrorAction SilentlyContinue).Source
        }
    }
}
if (-not $meson) { Stop-Build "meson not found; install it with 'python -m pip install meson ninja'" }

Write-Host "[build-dxvk] building DXVK d3d11+dxgi ($short)..."

# No stamp while the DLLs are being replaced, so a build that fails part-way is never taken for a finished one.
if (Test-Path $Stamp) { Remove-Item $Stamp -Force }

# Meson compile reconfigures existing builds and Ninja handles source changes incrementally.
if (-not (Test-Path (Join-Path $BuildDir 'build.ninja'))) {
    & $meson setup $BuildDir $DxvkSrc --vsenv @options
    if ($LASTEXITCODE -ne 0) { Stop-Build "meson setup failed" }
}

# An existing build folder may have been set up with other options.
& $meson configure $BuildDir @options
if ($LASTEXITCODE -ne 0) { Stop-Build "meson configure failed" }

& $meson compile -C $BuildDir
if ($LASTEXITCODE -ne 0) { Stop-Build "meson compile failed" }

if (-not ((Test-Path $D3d11Dll) -and (Test-Path $DxgiDll))) {
    Stop-Build "build reported success but dxvk_d3d11.dll/dxvk_dxgi.dll are missing"
}

if (-not $changes) { Set-Content -Path $Stamp -Value $buildKey -Encoding ascii }
Write-Host "[build-dxvk] done ($short)"
exit 0
