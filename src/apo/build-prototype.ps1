param([string]$OutputDirectory = '', [switch]$StaticRuntime)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
if (!$OutputDirectory) { $OutputDirectory = Join-Path $root 'artifacts\apo' }
$out = [IO.Path]::GetFullPath($OutputDirectory)
New-Item -ItemType Directory -Force -Path $out | Out-Null
$installation = & 'C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe' -version '[17.0,18.0)' -latest -products '*' -property installationPath
if (!$installation) { throw 'MSVC 2022 not found.' }
$vc = Get-ChildItem -LiteralPath (Join-Path $installation 'VC\Tools\MSVC') -Directory | Sort-Object Name -Descending | Select-Object -First 1
$sdk = 'C:\Program Files (x86)\Windows Kits\10'
$version = '10.0.26100.0'
$cl = Join-Path $vc.FullName 'bin\Hostx64\x64\cl.exe'
$common = @('/nologo', '/std:c++20', '/EHsc', '/MD', '/O2', '/fp:precise', '/W4', '/WX', '/utf-8', '/DUNICODE', '/D_UNICODE', "/I$root\src", "/I$($vc.FullName)\include")
if ($StaticRuntime) { $common = @($common | ForEach-Object { if ($_ -eq '/MD') { '/MT' } else { $_ } }) }
foreach ($folder in @('ucrt', 'shared', 'um', 'winrt')) { $common += "/I$sdk\Include\$version\$folder" }
$libraries = @("/LIBPATH:$($vc.FullName)\lib\x64", "/LIBPATH:$sdk\Lib\$version\ucrt\x64", "/LIBPATH:$sdk\Lib\$version\um\x64", 'ole32.lib', 'kernel32.lib', 'uuid.lib', 'propsys.lib')
$dllArgs = $common + @('/LD', "$root\src\apo\AuraApo.cpp", "/Fo$out\AuraApo.obj", '/link', '/MANIFEST:NO', "/DEF:$root\src\apo\AuraApo.def", "/OUT:$out\AuraApo.dll", "/IMPLIB:$out\AuraApo.lib") + $libraries
$testArgs = $common + @("$root\tests\ApoTests.cpp", "/Fo$out\ApoTests.obj", "/Fe$out\ApoTests.exe", '/link') + $libraries
@{ compiler = $cl; dllArguments = $dllArgs; testArguments = $testArgs; sdk = $version } | ConvertTo-Json -Depth 3 | Set-Content -LiteralPath (Join-Path $out 'commands.json') -Encoding utf8
& $cl @dllArgs 2>&1 | Tee-Object -FilePath (Join-Path $out 'dll-build.log')
if ($LASTEXITCODE -ne 0) { throw 'APO DLL compilation failed.' }
& $cl @testArgs 2>&1 | Tee-Object -FilePath (Join-Path $out 'tests-build.log')
if ($LASTEXITCODE -ne 0) { throw 'APO tests compilation failed.' }
& (Join-Path $out 'ApoTests.exe') (Join-Path $out 'AuraApo.dll') (Join-Path $out 'results.json') 2>&1 | Tee-Object -FilePath (Join-Path $out 'tests.log')
if ($LASTEXITCODE -ne 0) { throw 'APO contract tests failed.' }
