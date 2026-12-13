# Build the release zip: dist\bo2-zombies-splitscreen-<version>.zip
#   powershell -ExecutionPolicy Bypass -File tools\package.ps1 -Version 0.1.0
# Needs mod\out\xinput1_3.dll (bash mod/build_mingw.sh with VERSION=<version>) and the compiled scripts in
# mod\scripts\compiled (checked in).
param([Parameter(Mandatory)][string]$Version)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path "$PSScriptRoot\..").Path
$dll = "$root\mod\out\xinput1_3.dll"
if (-not (Test-Path $dll)) { throw "Build the DLL first: VERSION=$Version bash mod/build_mingw.sh" }
$name = "bo2-zombies-splitscreen-$Version"
$stage = "$root\dist\$name"
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
New-Item -ItemType Directory -Force "$stage\game-files\t6mod_scripts", "$stage\windows", "$stage\steamos" | Out-Null
Copy-Item $dll, "$root\mod\t6mod.ini" "$stage\game-files\"
Copy-Item "$root\mod\scripts\compiled\t6\*" "$stage\game-files\t6mod_scripts\" -Recurse
Copy-Item "$root\windows\*.ps1" "$stage\windows\"
Copy-Item "$root\steamos\*.sh" "$stage\steamos\"
Copy-Item "$root\Install.bat", "$root\Play.bat", "$root\README.md", "$root\LICENSE" $stage
$zip = "$root\dist\$name.zip"
if (Test-Path $zip) { Remove-Item $zip }
Compress-Archive -Path $stage -DestinationPath $zip
Get-ChildItem $stage -Recurse -File | ForEach-Object { $_.FullName.Substring($stage.Length + 1) }
"-> $zip"
