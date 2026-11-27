<#
.SYNOPSIS
    Compile orbis_emu en une commande (Windows x64).

.DESCRIPTION
    Cherche automatiquement une chaine de compilation MSYS2 (UCRT64, MINGW64 ou CLANG64),
    CMake et Ninja, puis configure et compile dans .\build.

    Exemples :
      .\build.ps1                    # compile (Release + symboles)
      .\build.ps1 -Clang             # force Clang au lieu de GCC
      .\build.ps1 -Install           # installe d'abord les paquets MSYS2 manquants
      .\build.ps1 -Clean             # repart d'un dossier build vide
      .\build.ps1 -Msys2 D:\msys64   # MSYS2 installe ailleurs

    Prerequis : MSYS2 (https://www.msys2.org). Si les outils manquent, relancez avec -Install
    ou, dans un terminal MSYS2 :
      pacman -S --needed mingw-w64-ucrt-x86_64-toolchain mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja
#>
param(
    [switch]$Clang,
    [switch]$Install,
    [switch]$Clean,
    [string]$Msys2 = "",
    [ValidateSet("RelWithDebInfo", "Release", "Debug")]
    [string]$Config = "RelWithDebInfo",
    [string]$BuildDir = "build"
)

$ErrorActionPreference = "Stop"
Set-Location -Path $PSScriptRoot

function Find-Msys2Root {
    $cands = @()
    if ($Msys2) { $cands += $Msys2 }
    if ($env:MSYS2_ROOT) { $cands += $env:MSYS2_ROOT }
    $cands += "C:\msys64", "D:\msys64", "E:\msys64", "$env:USERPROFILE\msys64",
              "$env:USERPROFILE\scoop\apps\msys2\current", "C:\tools\msys64"
    foreach ($key in "HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\*",
                     "HKLM:\Software\Microsoft\Windows\CurrentVersion\Uninstall\*") {
        try {
            Get-ItemProperty $key -ErrorAction Stop | Where-Object { $_.DisplayName -like "MSYS2*" -and $_.InstallLocation } |
                ForEach-Object { $cands += $_.InstallLocation }
        } catch {}
    }
    foreach ($c in $cands) { if ($c -and (Test-Path (Join-Path $c "usr\bin\bash.exe"))) { return (Resolve-Path $c).Path } }
    return $null
}

$root = Find-Msys2Root
if (-not $root) {
    Write-Host "MSYS2 introuvable." -ForegroundColor Red
    Write-Host "Installez-le depuis https://www.msys2.org (ou winget install MSYS2.MSYS2), puis relancez :"
    Write-Host "  .\build.ps1 -Install"
    Write-Host "Si MSYS2 est installe ailleurs : .\build.ps1 -Msys2 'X:\chemin\msys64'"
    exit 1
}
Write-Host "MSYS2 : $root"

# Environnements MSYS2 par ordre de preference
$envs = if ($Clang) { @("clang64", "ucrt64", "mingw64") } else { @("ucrt64", "mingw64", "clang64") }
$pkgPrefix = @{ ucrt64 = "mingw-w64-ucrt-x86_64"; mingw64 = "mingw-w64-x86_64"; clang64 = "mingw-w64-clang-x86_64" }

function Test-Env($e) {
    $bin = Join-Path $root "$e\bin"
    $cxx = if ($Clang -or $e -eq "clang64") { "clang++.exe" } else { "g++.exe" }
    return (Test-Path (Join-Path $bin $cxx)) -and (Test-Path (Join-Path $bin "cmake.exe")) -and (Test-Path (Join-Path $bin "ninja.exe"))
}

$chosen = $envs | Where-Object { Test-Env $_ } | Select-Object -First 1
if (-not $chosen -and $Install) {
    $e = $envs[0]
    $p = $pkgPrefix[$e]
    $pkgs = if ($Clang -or $e -eq "clang64") { "$p-clang $p-lld" } else { "$p-gcc" }
    $pkgs += " $p-cmake $p-ninja"
    Write-Host "Installation des paquets MSYS2 ($e) : $pkgs" -ForegroundColor Yellow
    & (Join-Path $root "usr\bin\bash.exe") -lc "pacman -S --needed --noconfirm $pkgs"
    if ($LASTEXITCODE -ne 0) { Write-Host "pacman a echoue. Essayez d'abord : pacman -Syu (dans MSYS2)" -ForegroundColor Red; exit 1 }
    $chosen = $envs | Where-Object { Test-Env $_ } | Select-Object -First 1
}
if (-not $chosen) {
    $e = $envs[0]; $p = $pkgPrefix[$e]
    Write-Host "Aucune chaine de compilation complete trouvee dans $root." -ForegroundColor Red
    Write-Host "Relancez avec -Install, ou dans un terminal MSYS2 :"
    if ($Clang) { Write-Host "  pacman -S --needed $p-clang $p-lld $p-cmake $p-ninja" }
    else { Write-Host "  pacman -S --needed $p-gcc $p-cmake $p-ninja" }
    exit 1
}

$bin = Join-Path $root "$chosen\bin"
$env:PATH = "$bin;$(Join-Path $root 'usr\bin');$env:PATH"
$cxx = if ($Clang -or $chosen -eq "clang64") { Join-Path $bin "clang++.exe" } else { Join-Path $bin "g++.exe" }
Write-Host "Environnement : $chosen ($cxx)"

# Un cache CMake cree avec un autre compilateur / generateur fait echouer la configuration
$cache = Join-Path $BuildDir "CMakeCache.txt"
if ($Clean -and (Test-Path $BuildDir)) { Remove-Item $BuildDir -Recurse -Force }
elseif (Test-Path $cache) {
    $old = (Select-String -Path $cache -Pattern "^CMAKE_CXX_COMPILER:\w+=(.*)$" | Select-Object -First 1)
    $oldGen = (Select-String -Path $cache -Pattern "^CMAKE_GENERATOR:\w+=(.*)$" | Select-Object -First 1)
    $sameCxx = $old -and ((Resolve-Path $old.Matches[0].Groups[1].Value -ErrorAction SilentlyContinue).Path -eq (Resolve-Path $cxx).Path)
    $sameGen = $oldGen -and $oldGen.Matches[0].Groups[1].Value -eq "Ninja"
    if (-not ($sameCxx -and $sameGen)) {
        Write-Host "Cache CMake d'un autre compilateur/generateur : nettoyage de $BuildDir" -ForegroundColor Yellow
        Remove-Item $BuildDir -Recurse -Force
    }
}

Get-Process orbis_emu -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue

& (Join-Path $bin "cmake.exe") -S . -B $BuildDir -G Ninja "-DCMAKE_BUILD_TYPE=$Config" "-DCMAKE_CXX_COMPILER=$cxx" "-DCMAKE_MAKE_PROGRAM=$(Join-Path $bin 'ninja.exe')"
if ($LASTEXITCODE -ne 0) { Write-Host "La configuration CMake a echoue (voir ci-dessus)." -ForegroundColor Red; exit 1 }

& (Join-Path $bin "cmake.exe") --build $BuildDir -j
if ($LASTEXITCODE -ne 0) { Write-Host "La compilation a echoue (voir ci-dessus)." -ForegroundColor Red; exit 1 }

$exe = Join-Path $BuildDir "orbis_emu.exe"
Write-Host "OK : $((Resolve-Path $exe).Path)" -ForegroundColor Green
