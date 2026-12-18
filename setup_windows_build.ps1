# Bootstraps a Windows build environment for Newtonia (MSYS2/UCRT64) and
# builds the game — repeatable and idempotent, safe to re-run any time.
#
#   ./setup_windows_build.ps1                 # toolchain + netplay deps + build + selftest
#   ./setup_windows_build.ps1 -SkipNetplay    # plain (netless) build: make NETPLAY=0
#   ./setup_windows_build.ps1 -SkipBuild      # toolchain/deps only, no game build
#
# Mirrors .github/workflows/windows.yml: MSYS2 UCRT64 gcc + freeglut, static
# SDL2/SDL2_mixer built from source (build_sdl_deps_mingw.sh), and a static
# libdatachannel for the default netplay build (built by build_netplay_deps.sh, which has a matching Windows branch).
#
# After setup, day-to-day builds don't need this script: open the
# "MSYS2 UCRT64" shell and run `make -j8` (netplay by default) or
# `make NETPLAY=0 -j8` for a netless binary.

param(
    [switch]$SkipNetplay,
    [switch]$SkipBuild
)

$ErrorActionPreference = 'Stop'
$Msys = 'C:\msys64'
$Bash = "$Msys\usr\bin\bash.exe"
$Repo = ($PSScriptRoot -replace '\\', '/')

function Invoke-Mingw([string]$Cmd) {
    $env:MSYSTEM = 'UCRT64'
    & $Bash -lc $Cmd
    if ($LASTEXITCODE) { throw "MSYS2 command failed (exit $LASTEXITCODE): $Cmd" }
}

# --- MSYS2 itself ----------------------------------------------------------
$fresh = -not (Test-Path $Bash)
if ($fresh) {
    Write-Host '== installing MSYS2 (winget)'
    winget install --id MSYS2.MSYS2 --accept-package-agreements --accept-source-agreements --silent
    if (-not (Test-Path $Bash)) { throw "MSYS2 install failed: $Bash not found" }
} else {
    Write-Host "== MSYS2 already installed at $Msys"
}

# --- packages ---------------------------------------------------------------
# First -Syu on a fresh install may only stage core packages; run it twice.
Write-Host '== updating MSYS2 packages'
# --ask=4 answers yes to pacman's "Remove X?" conflict prompt, which --noconfirm alone
# declines (needed since MSYS2 split gcc-libs into libgcc).
Invoke-Mingw 'pacman -Syu --noconfirm --ask=4'
if ($fresh) { Invoke-Mingw 'pacman -Syu --noconfirm --ask=4' }

Write-Host '== installing toolchain packages'
Invoke-Mingw ('pacman -S --noconfirm --ask=4 --needed make git ' +
    'mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-pkgconf ' +
    'mingw-w64-ucrt-x86_64-freeglut ' +
    'mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja mingw-w64-ucrt-x86_64-openssl')

# --- static SDL2 + SDL2_mixer -------------------------------------------------
# Built from pinned source (build_sdl_deps_mingw.sh): MSYS2's SDL2_mixer now
# pulls in sdl2-compat, which has no static libSDL2.a (2026-11-09). Remove any
# pacman SDL2 packages first, or their headers and .pc files would shadow ours.
Write-Host '== removing pacman SDL2 packages (if any)'
Invoke-Mingw ('for p in mingw-w64-ucrt-x86_64-SDL2_mixer mingw-w64-ucrt-x86_64-sdl2-mixer ' +
    'mingw-w64-ucrt-x86_64-sdl2-compat mingw-w64-ucrt-x86_64-SDL2; do ' +
    'if pacman -Q $p >/dev/null 2>&1; then pacman -Rdd --noconfirm $p; fi; done')
Write-Host '== building static SDL2 + SDL2_mixer'
Invoke-Mingw "cd '$Repo' && ./build_sdl_deps_mingw.sh"

# --- netplay deps (static libdatachannel into ./netplay-libs) ---------------
if (-not $SkipNetplay) {
    # The archives link the C runtime of the MSYS2 environment that built
    # them (MINGW64: MSVCRT, UCRT64: UCRT), and build_netplay_deps.sh records
    # which in netplay-libs/.msystem. A prefix from another environment, or
    # one with no record (built before the 2026-12 move to UCRT64), is
    # rebuilt: linked into a UCRT64 exe it fails, or mixes two C runtimes.
    $have = Test-Path "$Repo/netplay-libs/include/rtc/rtc.h"
    $builtIn = if (Test-Path "$Repo/netplay-libs/.msystem") {
        (Get-Content "$Repo/netplay-libs/.msystem" -TotalCount 1).Trim() } else { '' }
    if ($have -and $builtIn -ne 'UCRT64') {
        $was = if ($builtIn) { $builtIn } else { 'MINGW64 (unrecorded)' }
        Write-Host "== netplay deps were built under $was - removing netplay-libs/ to rebuild under UCRT64"
        Remove-Item -Recurse -Force "$Repo/netplay-libs"
        $have = $false
    }
    if ($have) {
        Write-Host '== netplay deps already present (netplay-libs/) — skipping; delete the dir to force a rebuild'
    } else {
        Write-Host '== building netplay deps (libdatachannel)'
        Invoke-Mingw "cd '$Repo' && ./build_netplay_deps.sh"
    }
}

# --- build + selftest --------------------------------------------------------
if (-not $SkipBuild) {
    if ($SkipNetplay) {
        Write-Host '== building newtonia.exe (netless: NETPLAY=0)'
        Invoke-Mingw "cd '$Repo' && make NETPLAY=0 -j8"
    } else {
        Write-Host '== building newtonia.exe (netplay, the default)'
        Invoke-Mingw "cd '$Repo' && make -j8"
        Write-Host '== netplay loopback selftest'
        Invoke-Mingw "cd '$Repo' && NEWTONIA_NET_SELFTEST=1 SDL_AUDIODRIVER=dummy ./newtonia.exe | tee selftest.log; grep -q 'NET SELFTEST PASS' selftest.log"
    }
}

Write-Host ''
Write-Host 'Done. Day-to-day: open the "MSYS2 UCRT64" shell and run:'
Write-Host '  make -j8              # netplay build (the default)'
Write-Host '  make NETPLAY=0 -j8    # plain netless build'
