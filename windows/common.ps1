# Shared helpers for the Windows scripts: find Steam and the game, read Steam's offline setting.
function Get-SteamPath {
    $p = (Get-ItemProperty -Path 'HKCU:\Software\Valve\Steam' -Name SteamPath -ErrorAction SilentlyContinue).SteamPath
    if (-not $p) { $p = 'C:\Program Files (x86)\Steam' }
    return ($p -replace '/', '\')
}
function Find-Bo2Folder {
    $steam = Get-SteamPath
    $libs = @($steam)
    $vdf = Join-Path $steam 'steamapps\libraryfolders.vdf'
    if (Test-Path $vdf) {
        foreach ($m in [regex]::Matches((Get-Content $vdf -Raw), '"path"\s+"([^"]+)"')) { $libs += ($m.Groups[1].Value -replace '\\', '\') }
    }
    foreach ($l in $libs | Select-Object -Unique) {
        $g = Join-Path $l 'steamapps\common\Call of Duty Black Ops II'
        if (Test-Path (Join-Path $g 't6zm.exe')) { return $g }
    }
    return $null
}
function Test-SteamOffline {
    # Steam writes "WantsOfflineMode" "1" for the signed-in account when you pick Steam > Go Offline.
    $f = Join-Path (Get-SteamPath) 'config\loginusers.vdf'
    if (-not (Test-Path $f)) { return $false }
    return [bool](Select-String -Path $f -Pattern '"WantsOfflineMode"\s+"1"' -Quiet)
}
