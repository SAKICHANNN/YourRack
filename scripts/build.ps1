param([string]$Configuration = 'Release', [ValidateRange(1, 16)][int]$Parallel = 1,
      [string]$AppOutputDirectory, [string]$BuildDirectory = $env:YOURRACK_BUILD_DIRECTORY,
      [ValidatePattern('^[A-Za-z0-9_+.-]*$')][string]$Target)
$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent $PSScriptRoot
$localBuildDirectory = Join-Path $projectRoot '.yourrack-build-directory'
if (-not $BuildDirectory -and (Test-Path -LiteralPath $localBuildDirectory -PathType Leaf)) {
    $BuildDirectory = (Get-Content -LiteralPath $localBuildDirectory -Raw -Encoding UTF8).Trim()
}
if ($BuildDirectory) {
    if ($BuildDirectory -notmatch '^(?:[A-Za-z]:[\\/]|[\\/]{2}[^\\/]+[\\/][^\\/]+(?:[\\/]|$))') {
        throw 'BuildDirectory must be an absolute directory; no build was started.'
    }
    $buildRoot = [IO.Path]::GetFullPath($BuildDirectory)
    if ($buildRoot.TrimEnd('\', '/') -eq [IO.Path]::GetPathRoot($buildRoot).TrimEnd('\', '/')) {
        throw 'BuildDirectory must be a project-owned subdirectory, not a volume/share root.'
    }
} else { $buildRoot = Join-Path $projectRoot 'build/windows-x64' }
$vswherePath = 'C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe'
$installation = & $vswherePath -version '[17.0,18.0)' -latest -products '*' -property installationPath
if (-not $installation) { throw 'MSVC 2022 C++ BuildTools required.' }
$cmakeExe = Join-Path $installation 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
$configureArgs = @('-S', $projectRoot, '-B', $buildRoot, '-G', 'Visual Studio 17 2022', '-A', 'x64')
if ($PSBoundParameters.ContainsKey('AppOutputDirectory')) {
    # Accept drive-absolute or UNC paths on both Windows PowerShell 5.1 and pwsh.
    if ($AppOutputDirectory -and $AppOutputDirectory -notmatch '^(?:[A-Za-z]:[\\/]|[\\/]{2}[^\\/]+[\\/][^\\/]+(?:[\\/]|$))') {
        throw 'AppOutputDirectory must be an absolute path, or empty to restore the default output.'
    }
    $configureArgs += "-DAURA_APP_OUTPUT_DIRECTORY:PATH=$AppOutputDirectory"
}
& $cmakeExe @configureArgs
if ($LASTEXITCODE -ne 0) { throw 'CMake configure failed.' }
$buildArgs = @('--build', $buildRoot, '--config', $Configuration, '--parallel', $Parallel)
if ($Target) { $buildArgs += @('--target', $Target) }
# Do not leave MSBuild nodes resident after this explicitly owned build.
& $cmakeExe @buildArgs -- '-nodeReuse:false'
if ($LASTEXITCODE -ne 0) { throw 'Build failed.' }
$outputEntry = Get-Content (Join-Path $buildRoot 'CMakeCache.txt') -Encoding UTF8 |
    Where-Object { $_.StartsWith('AURA_APP_OUTPUT_DIRECTORY:PATH=') } | Select-Object -First 1
$appOutput = if ($outputEntry) { $outputEntry.Substring('AURA_APP_OUTPUT_DIRECTORY:PATH='.Length) } else { '' }
if ($appOutput) { Write-Output (Join-Path $appOutput "$Configuration/YourRack.exe") }
else { Write-Output (Join-Path $buildRoot "AuraRack_artefacts/$Configuration/YourRack.exe") }
