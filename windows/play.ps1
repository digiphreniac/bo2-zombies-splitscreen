# Start the modded copy of the game. Steam must be running and in offline mode.
#   powershell -ExecutionPolicy Bypass -File play.ps1 [-Windowed]
param([switch]$Windowed)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\common.ps1"
$loc = Join-Path $PSScriptRoot 'install-location.txt'
$dir = if (Test-Path $loc) { (Get-Content $loc -TotalCount 1).Trim() } else { 'C:\Games\bo2-splitscreen' }
if (-not (Test-Path "$dir\t6zm.exe")) { Write-Output "The mod is not installed yet ($dir). Double-click Install.bat first."; exit 1 }
if (-not (Get-Process steam -ErrorAction SilentlyContinue)) { Write-Output 'Start Steam first (in offline mode), then try again.'; exit 1 }
if (-not (Test-SteamOffline)) {
    Write-Output 'Steam is not in offline mode. In Steam, open the Steam menu (top left) and pick "Go Offline...", then try again.'
    Write-Output '(The mod also checks this itself and closes the game if Steam is online.)'
    exit 2
}
if (Get-Process t6zm -ErrorAction SilentlyContinue) { Write-Output 'The game is already running.'; exit 1 }
# PlayStation controllers only reach the game through DS4Windows (see README, Usage).
$ps = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.FriendlyName -match 'DualSense|DUALSHOCK|^Wireless Controller' }
if ($ps -and -not (Get-Process DS4Windows -ErrorAction SilentlyContinue)) {
    Write-Output 'A PlayStation controller is connected but DS4Windows is not running: open DS4Windows first, or the game will not see that controller.'
}
$args2 = @('+set logfile 2')
if ($Windowed) { $args2 += '+set r_fullscreen 0' }
Start-Process -FilePath "$dir\t6zm.exe" -WorkingDirectory $dir -ArgumentList ($args2 -join ' ')
Write-Output 'Started. At the main menu pick SPLIT-SCREEN, choose a map, then players 2-4 press A to join and Start Match.'
