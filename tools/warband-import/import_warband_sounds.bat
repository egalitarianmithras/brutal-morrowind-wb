@echo off
rem Copies Warband's clash and bow sounds from your own install into a Sound folder next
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
# Each folder under Sound\warband, and the files of Warband's sound of that name.
function Numbered($stem, $numbers) { $numbers | ForEach-Object { "$stem$_.ogg" } }
$clash = @()
foreach ($n in '09', '10', '12', '13') { $clash += "sword_clank_metal_$n.ogg", "sword_clank_metal_${n}b.ogg" }
$clash += 's_swordClash2.wav', 's_swordClash3.wav'
$sets = [ordered]@{
    'clash'           = $clash
    'bow_pull'        = @('pull_bow_1.ogg')
    'bow_release'     = @('release_bow_1.ogg')
}
$count = 0
$total = 0
$missing = @()
foreach ($set in $sets.Keys) {
    $target = Join-Path $env:OUTDIR (Join-Path 'Sound\warband' $set)
    New-Item -ItemType Directory -Force -Path $target | Out-Null
    foreach ($name in $sets[$set]) {
        $total++
        $found = $false
        foreach ($dir in 'Modules\Native\Sounds', 'Sounds') {
            $from = Join-Path $game (Join-Path $dir $name)
            if (Test-Path -LiteralPath $from) {
                Copy-Item -LiteralPath $from -Destination (Join-Path $target $name.ToLower()) -Force
                $count++
                $found = $true
                break
            }
        }
        if (-not $found) { $missing += $name }
    }
}
if ($count -eq 0) { throw 'None of the sounds were found in that Warband folder.' }
Write-Host "Done: copied $count of $total sounds to $(Join-Path $env:OUTDIR 'Sound\warband')"
if ($missing) { Write-Host "Not in your Warband install: $($missing -join ', ')" }
