@echo off
rem Copies Warband's weapon-clash sounds from your own install into a Sound folder next
rem to this file. Put this file beside your Animations folder. Changes nothing in Warband.
set "OUTDIR=%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -Command "$s = Get-Content -LiteralPath '%~f0' -Raw; iex $s.Substring($s.LastIndexOf('#PS#') + 4)"
pause
exit /b
#PS#

$ErrorActionPreference = 'Stop'
$game = $env:WARBAND
if (-not $game) { $game = 'C:\Program Files (x86)\Steam\steamapps\common\MountBlade Warband' }
if (-not (Test-Path -LiteralPath (Join-Path $game 'Sounds'))) {
    $game = (Read-Host 'Paste the path of your Warband folder, then press Enter').Trim('"', ' ')
}
if (-not (Test-Path -LiteralPath (Join-Path $game 'Sounds'))) { throw 'That folder does not contain Sounds.' }
# Warband's sword_clash_1, 2 and 3.
$names = @()
foreach ($n in '09', '10', '12', '13') { $names += "sword_clank_metal_$n.ogg", "sword_clank_metal_${n}b.ogg" }
$names += 's_swordClash2.wav', 's_swordClash3.wav'
$target = Join-Path $env:OUTDIR 'Sound\warband\clash'
New-Item -ItemType Directory -Force -Path $target | Out-Null
$count = 0
$missing = @()
foreach ($name in $names) {
    $before = $count
    foreach ($dir in 'Modules\Native\Sounds', 'Sounds') {
        $from = Join-Path $game (Join-Path $dir $name)
        if (Test-Path -LiteralPath $from) {
            Copy-Item -LiteralPath $from -Destination (Join-Path $target $name.ToLower()) -Force
            $count++
            break
        }
    }
    if ($count -eq $before) { $missing += $name }
}
if ($count -eq 0) { throw 'None of the clash sounds were found in that Warband folder.' }
Write-Host "Done: copied $count of $($names.Count) sounds to $target"
if ($missing) { Write-Host "Not in your Warband install (this is fine): $($missing -join ', ')" }
