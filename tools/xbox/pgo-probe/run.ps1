$ErrorActionPreference = "Continue"
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath
$tools = Get-ChildItem "$vs\VC\Tools\MSVC" -Directory -Filter "14.51.*" | Select-Object -First 1
"toolset $($tools.FullName)"
$bin = "$($tools.FullName)\bin\Hostx64\x64"
Get-Content "$($tools.FullName)\include\pgobootrun.h" | Select-Object -Last 60
$work = "$env:RUNNER_TEMP\pgo"; New-Item -ItemType Directory -Force $work | Out-Null
$src = $PSScriptRoot
$env:JADYX_VCVARS_VER = "14.51"
Push-Location $work
@"
call "$vs\VC\Auxiliary\Build\vcvarsall.bat" x64 -vcvars_ver=14.51
cl /nologo /std:c++20 /O2 /EHsc $src\contain.cpp /Fe:contain.exe
cl /nologo /std:c++20 /O2 /GL /MD /EHsc /c $src\work.cpp /Fo:work.obj
cl /nologo /std:c++20 /O2 /MD /EHsc /c $src\early.cpp /Fo:early.obj
mkdir plain import delay
link /nologo /LTCG /OUT:plain\work.exe work.obj pgobootrun.lib
link /nologo /LTCG /FASTGENPROFILE:PGD=$work\import.pgd /OUT:import\work.exe work.obj early.obj pgobootrun.lib
link /nologo /LTCG /FASTGENPROFILE:PGD=$work\delay.pgd /DELAYLOAD:pgort140.dll /OUT:delay\work.exe work.obj early.obj pgobootrun.lib delayimp.lib
copy "$bin\onecore\pgort140.dll" import\
copy "$bin\onecore\pgort140.dll" delay\
copy "$($tools.FullName)\..\..\Redist\MSVC\nothing" nul
"@ | Set-Content build.bat -Encoding ascii
cmd /c build.bat
$env:PATH = "$env:SystemRoot\System32;$env:SystemRoot"
foreach ($kind in "plain", "import", "delay") {
    New-Item -ItemType Directory -Force "$work\out-$kind" | Out-Null
    $t = Measure-Command { & "$work\$kind\work.exe" "$work\out-$kind" set }
    "$kind : $($t.TotalMilliseconds) ms, exit $LASTEXITCODE"
}
"--- where the profiles went"
Get-ChildItem $work, $env:TEMP, "$env:LOCALAPPDATA\Temp" -Recurse -Filter "*.pgc" -ErrorAction SilentlyContinue | ForEach-Object { "$($_.FullName) $($_.Length)" }
Get-ChildItem $work -Filter "*.pgd" | ForEach-Object { "$($_.FullName) $($_.Length)" }
"--- in an app container"
icacls $work /grant "*S-1-15-2-1:(OI)(CI)RX" /T | Out-Null
foreach ($kind in "delay", "import", "plain") {
    "=== $kind in the container"
    & "$work\contain.exe" "$work\$kind\work.exe" $kind
    "contain.exe ended with $LASTEXITCODE"
}
Pop-Location
exit 0
