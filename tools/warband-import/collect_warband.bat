@echo off
rem Zips the animation files from your own Warband install. Changes nothing in the game.
set "OUTDIR=%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -Command "$s = Get-Content -LiteralPath '%~f0' -Raw; iex $s.Substring($s.LastIndexOf('#PS#') + 4)"
pause
exit /b
#PS#

$ErrorActionPreference = 'Stop'
$game = $env:WARBAND
if (-not $game) { $game = 'C:\Program Files (x86)\Steam\steamapps\common\MountBlade Warband' }
if (-not (Test-Path -LiteralPath (Join-Path $game 'Modules/Native'))) {
    $game = (Read-Host 'Paste the path of your Warband folder, then press Enter').Trim('"', ' ')
}
if (-not (Test-Path -LiteralPath (Join-Path $game 'Modules/Native'))) { throw 'That folder does not contain Modules\Native.' }
$stage = Join-Path ([IO.Path]::GetTempPath()) ('wbcollect-' + [guid]::NewGuid().ToString('N'))
$latin = [Text.Encoding]::GetEncoding(28591)
$files = @()
foreach ($name in 'actions.txt', 'skins.txt') {
    $p = Join-Path $game "Modules/Native/$name"
    if (Test-Path -LiteralPath $p) { $files += Get-Item -LiteralPath $p }
}
foreach ($dir in 'CommonRes', 'Modules/Native/Resource') {
    $p = Join-Path $game $dir
    if (Test-Path -LiteralPath $p) {
        foreach ($f in Get-ChildItem -LiteralPath $p -Filter *.brf -File) {
            Write-Host "Checking $($f.Name)"
            $text = $latin.GetString([IO.File]::ReadAllBytes($f.FullName))
            if ($text.IndexOf('skeleton', [StringComparison]::Ordinal) -ge 0) { $files += $f }
        }
    }
}
# Optional: katana animations from the Gekokujo module.
$geko = $null
foreach ($name in 'Gekokujo - Daimyo Edition 3.1', 'Gekokujo - Daimyo Edition') {
    $p = Join-Path $game "Modules/$name"
    if (Test-Path -LiteralPath (Join-Path $p 'actions.txt')) { $geko = $p; break }
}
if ($geko) {
    Write-Host "Including katana animations from $geko"
    $files += Get-Item -LiteralPath (Join-Path $geko 'actions.txt')
    $p = Join-Path $geko 'Resource'
    if (Test-Path -LiteralPath $p) {
        foreach ($f in Get-ChildItem -LiteralPath $p -Filter *.brf -File) {
            Write-Host "Checking $($f.Name)"
            $text = $latin.GetString([IO.File]::ReadAllBytes($f.FullName))
            if ($text.IndexOf('skeleton', [StringComparison]::Ordinal) -ge 0) { $files += $f }
        }
    }
} else {
    Write-Host 'Gekokujo - Daimyo Edition not found, so no katana animations.'
}
$root = (Get-Item -LiteralPath $game).FullName
foreach ($f in $files) {
    $target = Join-Path $stage $f.FullName.Substring($root.Length).TrimStart('\', '/')
    New-Item -ItemType Directory -Force -Path (Split-Path $target) | Out-Null
    Copy-Item -LiteralPath $f.FullName -Destination $target
}
$zip = Join-Path $env:OUTDIR 'warband-animations.zip'
Compress-Archive -Path (Join-Path $stage '*') -DestinationPath $zip -Force
Remove-Item -LiteralPath $stage -Recurse -Force
Write-Host ("Done: {0} ({1} files, {2:N1} MB)" -f $zip, $files.Count, ((Get-Item -LiteralPath $zip).Length / 1MB))
