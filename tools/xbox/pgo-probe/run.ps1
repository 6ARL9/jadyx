$ErrorActionPreference = "Continue"
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath
$tools = Get-ChildItem "$vs\VC\Tools\MSVC" -Directory -Filter "14.51.*" | Select-Object -First 1
"toolset $($tools.FullName)"
$bin = "$($tools.FullName)\bin\Hostx64\x64"
Get-Content "$($tools.FullName)\include\pgobootrun.h" | Select-Object -Last 60
foreach ($dll in "$bin\pgort140.dll", "$bin\onecore\pgort140.dll") {
    "=== $dll"
    & "$bin\dumpbin.exe" /imports $dll | Select-String "\.dll|^\s+[0-9A-F]+ [A-Za-z_]" | ForEach-Object { $_.Line.Trim() }
}
$work = "$env:RUNNER_TEMP\pgo"; New-Item -ItemType Directory -Force $work | Out-Null
$src = $PSScriptRoot
$env:JADYX_VCVARS_VER = "14.51"
Push-Location $work
@"
call "$vs\VC\Auxiliary\Build\vcvarsall.bat" x64 -vcvars_ver=14.51
cl /nologo /std:c++20 /O2 /EHsc $src\contain.cpp /Fe:contain.exe
cl /nologo /std:c++20 /O2 /GL /MD /EHsc /c $src\work.cpp /Fo:work.obj
mkdir plain fast full
link /nologo /LTCG /OUT:plain\work.exe work.obj pgobootrun.lib
link /nologo /LTCG /FASTGENPROFILE:PGD=$work\fast.pgd /OUT:fast\work.exe work.obj pgobootrun.lib
link /nologo /LTCG /GENPROFILE:PGD=$work\full.pgd /OUT:full\work.exe work.obj pgobootrun.lib
copy "$bin\onecore\pgort140.dll" fast\
copy "$bin\onecore\pgort140.dll" full\
copy "$bin\pgomgr.exe" .
"@ | Set-Content build.bat -Encoding ascii
cmd /c build.bat
$env:PATH = "$env:SystemRoot\System32;$env:SystemRoot"
foreach ($kind in "plain", "fast", "full") {
    New-Item -ItemType Directory -Force "$work\out-$kind" | Out-Null
    $t = Measure-Command { & "$work\$kind\work.exe" "$work\out-$kind" set }
    "$kind : $($t.TotalMilliseconds) ms, exit $LASTEXITCODE"
}
"--- where the profiles went"
Get-ChildItem $work -Recurse -Filter "*.pgc" | ForEach-Object { "$($_.FullName) $($_.Length)" }
Get-ChildItem $work -Filter "*.pgd" | ForEach-Object { "$($_.FullName) $($_.Length)" }
"--- in an app container"
icacls $work /grant "*S-1-15-2-1:(OI)(CI)RX" /T | Out-Null
& "$work\contain.exe" "$work\fast\work.exe"
Pop-Location
exit 0
