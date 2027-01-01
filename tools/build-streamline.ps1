<#
.SYNOPSIS
    Build the packaged Streamline fork plugins. Does nothing when they are of the checked-out commit.
#>
$ErrorActionPreference = 'Stop'

$RepoRoot  = Split-Path -Parent $PSScriptRoot
$SlSrc     = Join-Path $RepoRoot 'extern\Streamline'
$Artifacts = Join-Path $SlSrc '_artifacts'
$ProjDir   = Join-Path $SlSrc '_project\vs2022'
$Sln       = Join-Path $ProjDir 'streamline.sln'
$Stamp     = Join-Path $Artifacts '.cs-sl-sha-Develop'

# Keep this list aligned with the top-level CMake staging filter.
$plugins = @('sl.interposer', 'sl.fsr', 'sl.fsr_g', 'sl.xess')

function Get-MissingPlugins { $plugins | Where-Object { -not (Test-Path (Join-Path $Artifacts "$_\Develop_x64\$_.dll")) } }

function Stop-Build([string]$Message) { Write-Error "[build-streamline] $Message"; exit 1 }

# The fork plugins include the FFX and XeSS headers.
foreach ($file in 'premake.lua', 'external\fidelityfx-sdk\Kits\FidelityFX\api\include', 'external\xess\inc') {
    if (-not (Test-Path (Join-Path $SlSrc $file))) {
        Stop-Build "extern/Streamline has no $file; run: git submodule update --init --recursive extern/Streamline"
    }
}

$sha = & git -C $SlSrc rev-parse HEAD
if ($LASTEXITCODE -ne 0) { Stop-Build "could not resolve the extern/Streamline revision" }
$short = $sha.Substring(0, 8)
$changes = & git -C $SlSrc status --porcelain
if ($LASTEXITCODE -ne 0) { Stop-Build "could not read the state of extern/Streamline" }

# A changed tree, new files included, always goes to MSBuild, which finds what to rebuild.
if (-not $changes -and -not (Get-MissingPlugins) -and (Test-Path $Stamp) -and ((Get-Content $Stamp -Raw).Trim() -eq $sha)) {
    Write-Host "[build-streamline] fork plugins up to date ($short) - skipping"
    exit 0
}

# Locate MSBuild before CMake initializes the compiler environment.
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$msbuild = $null
if (Test-Path $vswhere) {
    foreach ($folder in 'Bin\amd64', 'Bin') {
        if (-not $msbuild) {
            $msbuild = (& $vswhere -latest -products * -requires Microsoft.Component.MSBuild -find "MSBuild\**\$folder\MSBuild.exe" 2>$null | Select-Object -First 1)
        }
    }
}
if (-not $msbuild) { Stop-Build "MSBuild not found; install Visual Studio with the C++ workload" }

# The fork's projects name Visual Studio 2026's toolset.
$vsVersion = & $vswhere -latest -products * -requires Microsoft.Component.MSBuild -property installationVersion
if (-not $env:SL_PLATFORM_TOOLSET -and $vsVersion -like '17.*') { $env:SL_PLATFORM_TOOLSET = 'v143' }

# premake expands the source globs when it generates, so a new commit needs new project files.
Write-Host "[build-streamline] generating VS solution (setup.bat: packman + premake)..."
# setup.bat requires the Streamline root as cmd's working directory.
$prevEAP = $ErrorActionPreference; $ErrorActionPreference = 'Continue'
Push-Location -LiteralPath $SlSrc
try {
    & cmd /c '.\setup.bat vs2022' 2>&1 | Write-Host
    $setupExit = $LASTEXITCODE
} finally {
    Pop-Location
    $ErrorActionPreference = $prevEAP
}
if ($setupExit -ne 0 -or -not (Test-Path $Sln)) { Stop-Build "setup.bat did not produce $Sln" }

# No stamp while the DLLs are being replaced, so a build that fails part-way is never taken for a finished one.
if (Test-Path $Stamp) { Remove-Item $Stamp -Force }

Write-Host "[build-streamline] building fork plugins [$($plugins -join ', ')] ($short)..."

# Build projects directly because the generated solution rejects plugin target names.
foreach ($p in $plugins) {
    $vcxproj = Join-Path $ProjDir "$p.vcxproj"
    if (-not (Test-Path $vcxproj)) { Stop-Build "missing project $vcxproj" }
    & $msbuild $vcxproj /m /p:Configuration=Develop /p:Platform=x64 /v:minimal /nologo
    if ($LASTEXITCODE -ne 0) { Stop-Build "msbuild failed for $p" }
}

$missing = Get-MissingPlugins
if ($missing) {
    Stop-Build "build reported success but missing: $($missing -join ', ')"
}

if (-not $changes) { Set-Content -Path $Stamp -Value $sha -Encoding ascii }
Write-Host "[build-streamline] done ($short)"
exit 0
