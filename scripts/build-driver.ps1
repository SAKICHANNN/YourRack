param([string]$SourceDirectory = '', [string]$OutputDirectory = '')
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
if (!$SourceDirectory) { $SourceDirectory = Join-Path $root 'artifacts\driver-source' }
$source = (Resolve-Path -LiteralPath $SourceDirectory).Path
$artifactRoot = [IO.Path]::GetFullPath((Join-Path $root 'artifacts'))
if (!$OutputDirectory) { $OutputDirectory = Join-Path $artifactRoot 'driver-build' }
$out = [IO.Path]::GetFullPath($OutputDirectory)
if (!$out.StartsWith($artifactRoot + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase)) { throw 'Build output must be a child of workspace artifacts.' }
$ancestor = $out
while ($ancestor -and ![IO.Directory]::Exists($ancestor)) { $ancestor = [IO.Path]::GetDirectoryName($ancestor) }
while ($ancestor -and $ancestor.Length -ge $artifactRoot.Length) {
    if ((Get-Item -LiteralPath $ancestor -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) { throw 'Build output ancestry contains a reparse point.' }
    $ancestor = [IO.Path]::GetDirectoryName($ancestor)
}
$manifest = Get-Content -LiteralPath (Join-Path $source 'source-manifest.json') -Raw | ConvertFrom-Json
foreach ($entry in $manifest.files.PSObject.Properties) {
    $inputPath = [IO.Path]::GetFullPath((Join-Path $source $entry.Name))
    if (!$inputPath.StartsWith($source + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase)) { throw 'Manifest path escapes source directory.' }
    if ((Get-FileHash -LiteralPath $inputPath -Algorithm SHA256).Hash -ne $entry.Value) { throw "Source differs from prepared manifest: $($entry.Name)" }
}
New-Item -ItemType Directory -Force -Path $out | Out-Null
# Invalidate success before compiling: a failed rebuild cannot leave a stale
# success report eligible for package staging. No binaries are installed.
@{compiled=$false;installed=$false;signed=$false;audioVerified=$false;sourceManifest=$manifest} | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath (Join-Path $out 'build-evidence.json') -Encoding utf8
$installation = & 'C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe' -version '[17.0,18.0)' -latest -products '*' -property installationPath
if (!$installation) { throw 'MSVC 2022 not found.' }
$vc = Get-ChildItem -LiteralPath (Join-Path $installation 'VC\Tools\MSVC') -Directory | Sort-Object Name -Descending | Select-Object -First 1
$deps = Join-Path $root '.deps\driver-toolchain'
$wdk = Join-Path $deps 'microsoft.windows.wdk.x64.10.0.26100.6584\c'
$sdk = Join-Path $deps 'microsoft.windows.sdk.cpp.10.0.26100.6584\c'
$version = '10.0.26100.0'
$kmdf = '1.15'
$cl = Join-Path $vc.FullName 'bin\Hostx64\x64\cl.exe'
$linker = Join-Path $vc.FullName 'bin\Hostx64\x64\link.exe'
# Forward slash at the directory end avoids Windows PowerShell 5's trailing
# backslash escaping the closing native argument quote for paths with spaces.
$flags = @('/nologo','/c','/O2','/kernel','/GS','/Zl','/GR-','/Gz','/Gy','/GF','/W4','/WX','/external:W0','/utf-8','/std:c++17','/EHs-c-','/wd4603','/wd4627','/wd4986','/wd4987','/Zi',"/Fd$out\compile.pdb","/Fo$out/")
foreach ($definition in @('_WIN32','_WIN64','_AMD64_','AMD64','UNICODE','_UNICODE','PC_IMPLEMENTATION','_USE_WAVERT_','_USE_IPortClsRuntimePower','_NEW_DELETE_OPERATORS_','DEBUG_LEVEL=DEBUGLVL_TERSE','DEPRECATE_DDK_FUNCTIONS=1','NTDDI_VERSION=0x0A00000C','_WIN32_WINNT=0x0A00')) { $flags += "/D$definition" }
foreach ($include in @($source,(Join-Path $source 'EndpointsCommon'))) { $flags += "/I$include" }
foreach ($include in @("$wdk\Include\$version\km","$wdk\Include\wdf\kmdf\$kmdf","$sdk\Include\$version\shared",(Join-Path $vc.FullName 'include'),"$sdk\Include\$version\ucrt")) { $flags += "/external:I$include" }
[xml]$project = Get-Content -LiteralPath (Join-Path $source 'AURAVirtualAudio.vcxproj') -Raw
$files = @($project.Project.ItemGroup.ClCompile | Where-Object { $_.Include } | ForEach-Object { Join-Path $source $_.Include })
if ($files.Count -ne 12) { throw 'Unexpected driver translation unit set.' }
$libs = @("/LIBPATH:$wdk\Lib\$version\km\x64","/LIBPATH:$wdk\Lib\wdf\kmdf\x64\$kmdf",'portcls.lib','stdunk.lib','libcntpr.lib','ntoskrnl.lib','hal.lib','wmilib.lib','BufferOverflowFastFailK.lib','WdfLdr.lib','WdfDriverEntry.lib')
$linkFlags = @('/nologo','/driver','/subsystem:native,10.00','/kernel','/nodefaultlib','/machine:x64','/entry:FxDriverEntry','/incremental:no','/opt:ref','/opt:icf','/DEBUG:FULL',"/PDB:$out\AURAVirtualAudio.pdb",'/PDBALTPATH:AURAVirtualAudio.pdb',"/out:$out\AURAVirtualAudio.sys")
$objects = @($files | ForEach-Object { Join-Path $out ([IO.Path]::GetFileNameWithoutExtension($_) + '.obj') })
@{compiler=$cl;compileArguments=($flags+$files);linker=$linker;linkArguments=($linkFlags+$objects+$libs);wdk='10.0.26100.6584';kmdf=$kmdf;installed=$false;signed=$false} | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $out 'commands.json') -Encoding utf8
Set-Content -LiteralPath (Join-Path $out 'compile.log') -Value '' -Encoding utf8
& $cl @flags @files 2>&1 | Tee-Object -FilePath (Join-Path $out 'compile.log')
if ($LASTEXITCODE -ne 0) { throw 'Kernel source compilation failed; log retained.' }
Set-Content -LiteralPath (Join-Path $out 'link.log') -Value '' -Encoding utf8
& $linker @linkFlags @objects @libs 2>&1 | Tee-Object -FilePath (Join-Path $out 'link.log')
if ($LASTEXITCODE -ne 0) { throw 'Kernel link failed; log retained.' }
$binary = Join-Path $out 'AURAVirtualAudio.sys'
$symbols = Join-Path $out 'AURAVirtualAudio.pdb'
if (!(Test-Path -LiteralPath $symbols -PathType Leaf)) { throw 'Driver link completed without required debugging symbols.' }
@{compiled=$true;installed=$false;signed=$false;audioVerified=$false;binarySha256=(Get-FileHash -LiteralPath $binary -Algorithm SHA256).Hash;symbolsSha256=(Get-FileHash -LiteralPath $symbols -Algorithm SHA256).Hash;sourceManifest=$manifest;wdk='10.0.26100.6584';kmdf=$kmdf} | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath (Join-Path $out 'build-evidence.json') -Encoding utf8
Write-Output "Unsigned build only: $out\AURAVirtualAudio.sys. No registration, signing, installation or device changes."
