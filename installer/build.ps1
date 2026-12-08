param([Parameter(Mandatory)][string]$CameraBuild,[Parameter(Mandatory)][string]$FilterBuild,[Parameter(Mandatory)][string]$OutputDirectory)
$ErrorActionPreference='Stop'
$camera=(Resolve-Path -LiteralPath $CameraBuild).Path
$filter=(Resolve-Path -LiteralPath $FilterBuild).Path
$root=$PSScriptRoot
$dest=[IO.Path]::GetFullPath($OutputDirectory)
$work=Join-Path $dest 'setup-build'
New-Item -ItemType Directory -Force $work | Out-Null
Copy-Item -LiteralPath "$root/keyweave.manifest" -Destination "$work/keyweave.manifest" -Force
& python "$root/generate_payload.py" $camera $filter $work
if($LASTEXITCODE){throw 'Installer payload generation failed'}
$programFiles=[Environment]::GetEnvironmentVariable('ProgramFiles(x86)')
$vs=& "$programFiles\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if(!$vs){throw 'MSVC x64 build tools not found'}
$vc=Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
$version=[regex]::Match((Get-Content -Raw "$root/../version.h"),'(?m)^#define KEYWEAVE_VERSION "([0-9.]+)"').Groups[1].Value
if(!$version){throw 'Missing KeyWeave version'}
$exe=Join-Path $dest "KeyWeave-Setup-$version-Win64.exe"
Push-Location -LiteralPath $work
try {
    & $env:ComSpec /d /c ('call "'+$vc+'" >nul && cl /nologo /W4 /std:c++17 /O2 /EHsc /MT /utf-8 /D UNICODE /D _UNICODE /I . "'+$root+'/uninstall.cpp" /Fe:Uninstall-KeyWeave.exe /link /SUBSYSTEM:WINDOWS user32.lib shell32.lib advapi32.lib')
    if($LASTEXITCODE){throw 'Control Panel uninstaller build failed'}
    $len=(Get-Item -LiteralPath 'Uninstall-KeyWeave.exe').Length
    '999 RCDATA "Uninstall-KeyWeave.exe"' | Add-Content -Encoding ascii -LiteralPath payload.rc
    ('{L"Uninstall-KeyWeave.exe", 999, '+$len+', 3, false},') | Add-Content -Encoding ascii -LiteralPath payload.inc
    & $env:ComSpec /d /c ('call "'+$vc+'" >nul && rc /nologo /fo payload.res payload.rc && cl /nologo /W4 /std:c++17 /O2 /EHsc /MT /utf-8 /D UNICODE /D _UNICODE /I . "'+$root+'\setup.cpp" payload.res /Fe:"'+$exe+'" /link /SUBSYSTEM:WINDOWS /MANIFEST:NO user32.lib shell32.lib ole32.lib comctl32.lib cabinet.lib uuid.lib advapi32.lib')
    if($LASTEXITCODE){throw 'Installer build failed'}
} finally {Pop-Location}
Get-FileHash -LiteralPath $exe
