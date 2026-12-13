# Install the BO2 zombies split-screen mod on Windows.
# Makes a separate copy of the game (about 18 GB) in C:\Games\bo2-splitscreen and adds the mod to the copy, so the
# game in your Steam library stays exactly as it is (Steam updates and "verify files" never touch the mod).
#   powershell -ExecutionPolicy Bypass -File install.ps1 [-Dest D:\Games\bo2-splitscreen]
param([string]$Dest = 'C:\Games\bo2-splitscreen')
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\common.ps1"
$files = Join-Path (Split-Path $PSScriptRoot -Parent) 'game-files'
if (-not (Test-Path "$files\xinput1_3.dll")) { throw "game-files\xinput1_3.dll is missing: use the release zip from the Releases page." }
$src = Find-Bo2Folder
if (-not $src) { throw "Could not find Call of Duty: Black Ops II in your Steam library. Install it in Steam first." }
$dst = [IO.Path]::GetFullPath($Dest).TrimEnd('\')
if ($dst -like "$src*" -or $dst -like '*\steamapps\*') { throw "Pick a folder outside the Steam library (got $dst)." }
Write-Output "Copying the game from $src to $dst (about 18 GB; the first time takes a while) ..."
robocopy $src $dst /E /XO /R:1 /W:1 /NFL /NDL /NP | Out-Null
if ($LASTEXITCODE -ge 8) { throw "Copying failed (robocopy code $LASTEXITCODE)." }
Set-Content -NoNewline -Path "$dst\steam_appid.txt" -Value '212910'
Copy-Item "$files\xinput1_3.dll" $dst -Force
if (-not (Test-Path "$dst\t6mod.ini")) { Copy-Item "$files\t6mod.ini" $dst } else { Write-Output 'Kept your existing t6mod.ini.' }
if (Test-Path "$dst\t6mod_scripts") { Remove-Item "$dst\t6mod_scripts" -Recurse -Force }
Copy-Item "$files\t6mod_scripts" "$dst\t6mod_scripts" -Recurse
Set-Content -Path (Join-Path $PSScriptRoot 'install-location.txt') -Value $dst
Write-Output "Done. The mod is installed in $dst."
Write-Output 'To play: put Steam in offline mode, then double-click Play.bat.'
