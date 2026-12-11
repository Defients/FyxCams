param(
    [ValidateSet('Debug', 'Release', 'RelWithDebInfo', 'MinSizeRel')]
    [string]$Configuration = 'Release',
    [string]$BuildDir = 'build'
)

$ErrorActionPreference = 'Stop'

function Import-VisualStudioEnvironment {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (-not (Test-Path $vswhere)) {
        throw 'Visual Studio vswhere.exe was not found. Install Visual Studio Build Tools with the MSVC x64 workload.'
    }

    $vsPath = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vsPath) {
        throw 'No Visual Studio installation with the MSVC x64 toolchain was found.'
    }

    $vcvars = Join-Path $vsPath 'VC\Auxiliary\Build\vcvars64.bat'
    if (-not (Test-Path $vcvars)) {
        throw "MSVC environment script was not found at '$vcvars'."
    }

    # Ninja does not automatically initialize the MSVC environment. Import the
    # vcvars64.bat environment into this PowerShell process before invoking CMake.
    $environmentLines = cmd.exe /c "`"$vcvars`" >nul 2>&1 && set"
    foreach ($line in $environmentLines) {
        $separator = $line.IndexOf('=')
        if ($separator -gt 0) {
            $name = $line.Substring(0, $separator)
            $value = $line.Substring($separator + 1)
            Set-Item -Path "Env:$name" -Value $value
        }
    }

    return $vsPath
}

function Resolve-FyxCamCMake([string]$vsPath) {
    $cmake = Get-Command cmake.exe -ErrorAction SilentlyContinue
    if ($cmake) {
        return $cmake.Source
    }

    $bundled = Join-Path $vsPath 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
    if (Test-Path $bundled) {
        return $bundled
    }

    throw 'cmake.exe was not found on PATH or in the Visual Studio installation.'
}

function Add-FyxCamNinjaToPath([string]$vsPath) {
    $ninja = Get-Command ninja.exe -ErrorAction SilentlyContinue
    if ($ninja) {
        return
    }

    $ninjaDirectory = Join-Path $vsPath 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja'
    $ninjaPath = Join-Path $ninjaDirectory 'ninja.exe'
    if (-not (Test-Path $ninjaPath)) {
        throw "ninja.exe was not found on PATH or at '$ninjaPath'."
    }

    $env:Path = $ninjaDirectory + ';' + $env:Path
}

$repoRoot = Split-Path -Parent $PSScriptRoot
Push-Location $repoRoot
try {
    $vsPath = Import-VisualStudioEnvironment
    $cmakePath = Resolve-FyxCamCMake $vsPath
    Add-FyxCamNinjaToPath $vsPath

    Write-Host "Configuring FyxCam ($Configuration)..."
    & $cmakePath -S . -B $BuildDir -G Ninja "-DCMAKE_BUILD_TYPE=$Configuration"
    if ($LASTEXITCODE -ne 0) { throw "CMake configure failed with exit code $LASTEXITCODE" }

    Write-Host 'Building FyxCam...'
    & $cmakePath --build $BuildDir --config $Configuration
    if ($LASTEXITCODE -ne 0) { throw "Build failed with exit code $LASTEXITCODE" }

    Write-Host 'Running tests...'
    & $cmakePath --build $BuildDir --target test --config $Configuration
    if ($LASTEXITCODE -ne 0) { throw "Tests failed with exit code $LASTEXITCODE" }

    Write-Host "FyxCam build completed: $BuildDir"
} finally {
    Pop-Location
}
