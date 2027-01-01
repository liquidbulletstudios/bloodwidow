# Copyright (c) 2026-2027 LIQUIDBULLET Studios. All rights reserved.
# Source available, not open source: LICENSE.txt in the project root says what is allowed.
# Builds dist\Blood Widow\ (the program as it is installed) and dist\BloodWidowSetup.exe.
#   powershell -ExecutionPolicy Bypass -File packaging\build-installer.ps1 [-SkipBuild] [-Sign <how>]
# -Sign signs the program, its uninstaller and the installer. <how> is what tells signtool who signs:
#   Azure Artifact Signing:   -Sign '/dlib "C:\path\Azure.CodeSigning.Dlib.dll" /dmdf "C:\path\metadata.json"'
#   a certificate in Windows: -Sign '/sha1 <thumbprint>'
# Needs, all in %USERPROFILE%\.blood: Blood 0.0.26, its source, and LLVM 21; the C++ build tools of
# Visual Studio 2022 and a Windows SDK; and NSIS 3 (the copy in the Widow project (folder Snipe) will do).
param([switch]$SkipBuild, [string]$Sign)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
Set-Location $root

$version = (Select-String -Path package.blood -Pattern '^\s*version:\s*"([^"]+)"' | Select-Object -First 1).Matches[0].Groups[1].Value
if ($version -notmatch '^\d+\.\d+\.\d+$') { throw "Installer needs a plain x.y.z version, package.blood has '$version'" }
if (-not (Select-String -Quiet -SimpleMatch -Path src\prefs.blood -Pattern "VERSION: str = `"$version`"")) { throw "src\prefs.blood shows another version than package.blood ($version)" }

$makensis = @(
    "$PSScriptRoot\.tools\nsis\makensis.exe",
    "$root\..\Snipe\packaging\.tools\nsis\makensis.exe",
    "${env:ProgramFiles(x86)}\NSIS\makensis.exe",
    "$env:ProgramFiles\NSIS\makensis.exe",
    (Get-Command makensis -ErrorAction SilentlyContinue).Source
) | Where-Object { $_ -and (Test-Path $_) } | Select-Object -First 1
if (-not $makensis) { throw 'NSIS not found. Install NSIS 3, or unzip the portable NSIS zip so that packaging\.tools\nsis\makensis.exe exists.' }

$signing = ''
if ($Sign) {
    $signtool = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\bin\*\x64\signtool.exe" | Sort-Object { [version]$_.Directory.Parent.Name } -Descending | Select-Object -First 1
    if (-not $signtool) { throw 'signtool not found. It comes with the Windows SDK.' }
    $signing = "sign /q /fd SHA256 /tr http://timestamp.acs.microsoft.com /td SHA256 $Sign"
    # The installer script signs the uninstaller with it; quotes don't survive on a command line.
    $env:BLOODWIDOW_SIGN = "`"$($signtool.FullName)`" $signing"
}
function Protect-File($file) {
    if (-not $signing) { return }
    $p = Start-Process $signtool.FullName "$signing `"$file`"" -NoNewWindow -Wait -PassThru
    if ($p.ExitCode) { throw "Could not sign $file" }
}

$blood = "$env:USERPROFILE\.blood"
$source = "$blood\src-0.0.26"
$app = "$root\dist\Blood Widow"
$exe = "$app\blood-widow.exe"
New-Item -ItemType Directory -Force "$app\fonts" | Out-Null
if (-not $SkipBuild) {
    # For this run only.
    $env:BLOOD_HOME_DIR = $blood -replace '\\', '/'
    $env:BLOOD_CACHE_DIR = "$blood\cache"
    $env:BLOOD_TOOLCHAIN = 'local'
    # Any PC that Windows 11 runs on, and most that have Windows 10. Blood's default needs AVX2, which
    # cheaper and older processors don't have; captures are as fast without.
    $env:BLOOD_CPU = 'x86-64-v2'
    $env:BLOOD_CC = "$blood\llvm-21.1.8\bin\clang.exe"
    $env:BLOOD_PKG_OFFICIAL_REPO = $source -replace '\\', '/'
    $env:PATH = "$blood\0.0.26\bin;$blood\llvm-21.1.8\bin;$env:PATH"
    $vc = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\2022\BuildTools\VC"
    $tools = Get-ChildItem "$vc\Tools\MSVC" -Directory | Sort-Object Name -Descending | Select-Object -First 1
    if ($tools) {
        $env:VCINSTALLDIR = "$vc\"
        $env:VCToolsInstallDir = "$($tools.FullName)\"
    }
    $kit = "${env:ProgramFiles(x86)}\Windows Kits\10"
    $sdk = Get-ChildItem "$kit\Lib" -Directory | Where-Object { Test-Path "$($_.FullName)\um\x64\kernel32.lib" } | Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1
    if ($sdk) {
        $env:WindowsSdkDir = "$kit\"
        $env:WindowsSDKVersion = "$($sdk.Name)\"
        $env:UniversalCRTSdkDir = "$kit\"
        $env:UCRTVersion = $sdk.Name
    }
    blood build bloodwidow.main -o $exe --opt 3 --lto thin
    if ($LASTEXITCODE) { throw 'blood build failed' }
}
if (-not (Test-Path $exe)) { throw "Missing $exe; run without -SkipBuild." }
Protect-File $exe
Copy-Item "$root\assets\fonts\*" "$app\fonts\" -Force
Copy-Item "$root\LICENSE.txt" $app -Force

# Everything of others that is in the program: Blood's own licence and notices, and the font's.
$third = "$app\THIRD-PARTY-LICENSES.txt"
$line = '-' * 79
$parts = foreach ($f in @(@('The Blood language: runtime, standard library, UI library', "$source\LICENSE"), @('Notices of the Blood language', "$source\THIRD-PARTY-NOTICES.md"), @('Unicode data', "$source\UNICODE-LICENSE.txt"), @('The capture sound, from Bloodshot', "$root\packaging\licenses\bloodshot.txt"), @('JetBrains Mono', "$root\assets\fonts\OFL.txt"))) {
    $line; $f[0]; $line; ''; (Get-Content -Raw -Encoding UTF8 $f[1]).TrimEnd(); ''
}
[IO.File]::WriteAllText($third, (($parts -join "`n") -replace "`r?`n", "`r`n"), [Text.UTF8Encoding]::new($true))

$out = "$root\dist\BloodWidowSetup.exe"
[string[]]$more = if ($signing) { @('/DSIGN') } else { @() }
& $makensis /V2 @more /INPUTCHARSET UTF8 "/DVERSION=$version" "/DSRC=$root" "/DEXE=$exe" "/DICON=$root\assets\blood-widow.ico" "/DTHIRD=$third" "/DOUTFILE=$out" "$PSScriptRoot\blood-widow.nsi"
if ($LASTEXITCODE) { throw 'makensis failed' }
Protect-File $out
if (-not $signing) { Write-Warning 'Not signed: Windows will warn people who download it.' }
"{0}  ({1:N1} MB)" -f $out, ((Get-Item $out).Length / 1MB)
"SHA-256: " + (Get-FileHash $out -Algorithm SHA256).Hash.ToLower()
