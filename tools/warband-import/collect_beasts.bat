@echo off
rem Copies the beast race skeleton files out of your own Morrowind files. Changes nothing in the game.
set "OUTDIR=%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -Command "$s = Get-Content -LiteralPath '%~f0' -Raw; iex $s.Substring($s.LastIndexOf('#PS#') + 4)"
pause
exit /b
#PS#

$ErrorActionPreference = 'Stop'
$game = $env:MORROWIND
if (-not $game) { $game = 'C:\Program Files (x86)\Steam\steamapps\common\Morrowind' }
if (-not (Test-Path -LiteralPath (Join-Path $game 'Data Files/Morrowind.bsa'))) {
    $game = (Read-Host 'Paste the path of your Morrowind folder, then press Enter').Trim('"', ' ')
}
$bsa = Join-Path $game 'Data Files/Morrowind.bsa'
if (-not (Test-Path -LiteralPath $bsa)) { throw 'Data Files\Morrowind.bsa was not found in that folder.' }
$wanted = 'meshes\base_animkna.nif', 'meshes\base_animkna.kf', 'meshes\xbase_animkna.nif', 'meshes\xbase_animkna.kf'
$stage = Join-Path ([IO.Path]::GetTempPath()) ('mwcollect-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force -Path $stage | Out-Null
$stream = [IO.File]::OpenRead((Get-Item -LiteralPath $bsa).FullName)
$r = New-Object IO.BinaryReader($stream)
if ($r.ReadUInt32() -ne 256) { throw 'Not a Morrowind BSA archive.' }
$hashOffset = $r.ReadUInt32()
$count = $r.ReadUInt32()
$records = @(for ($i = 0; $i -lt 2 * $count; $i++) { $r.ReadUInt32() })
$offsets = @(for ($i = 0; $i -lt $count; $i++) { $r.ReadUInt32() })
$names = $r.ReadBytes($hashOffset - 12 * $count)
$dataStart = 12 + $hashOffset + 8 * $count
$found = 0
for ($i = 0; $i -lt $count; $i++) {
    $start = [int]$offsets[$i]
    $end = [Array]::IndexOf($names, [byte]0, $start)
    $name = [Text.Encoding]::ASCII.GetString($names, $start, $end - $start).ToLowerInvariant()
    if ($wanted -contains $name) {
        $stream.Position = $dataStart + $records[2 * $i + 1]
        [IO.File]::WriteAllBytes((Join-Path $stage $name.Substring(7)), $r.ReadBytes($records[2 * $i]))
        $found++
    }
}
$stream.Close()

# Mods can replace these files. Take loose copies from the game and from OpenMW's data folders too.
$folders = @(Join-Path $game 'Data Files')
$cfg = Join-Path ([Environment]::GetFolderPath('MyDocuments')) 'My Games/OpenMW/openmw.cfg'
if (Test-Path -LiteralPath $cfg) {
    foreach ($line in Get-Content -LiteralPath $cfg -Encoding UTF8) {
        if ($line -match '^\s*data\s*=\s*(.+?)\s*$') { $folders += $matches[1].Trim('"').Replace('&&', [string][char]0).Replace('&"', '"').Replace([string][char]0, '&') }
    }
}
$number = 0
foreach ($folder in ($folders | Select-Object -Unique)) {
    $number++
    foreach ($entry in $wanted) {
        $loose = Join-Path $folder $entry
        if (Test-Path -LiteralPath $loose) {
            $target = Join-Path $stage ("loose{0}" -f $number)
            New-Item -ItemType Directory -Force -Path $target | Out-Null
            Copy-Item -LiteralPath $loose -Destination $target
            Add-Content -LiteralPath (Join-Path $stage 'sources.txt') -Value ("loose{0}: {1}" -f $number, $loose)
            $found++
        }
    }
}
if ($found -eq 0) { throw 'None of the skeleton files were found.' }
$zip = Join-Path $env:OUTDIR 'beast-skeleton.zip'
Compress-Archive -Path (Join-Path $stage '*') -DestinationPath $zip -Force
Remove-Item -LiteralPath $stage -Recurse -Force
Write-Host ("Done: {0} ({1} files)" -f $zip, $found)
