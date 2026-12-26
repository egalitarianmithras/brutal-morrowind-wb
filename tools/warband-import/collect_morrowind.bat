@echo off
rem Copies Morrowind's skeleton files out of your own Morrowind.bsa. Changes nothing in the game.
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
$wanted = 'meshes\xbase_anim.nif', 'meshes\xbase_anim.kf', 'meshes\xbase_anim.1st.nif', 'meshes\xbase_anim.1st.kf'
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
if ($found -eq 0) { throw 'None of the skeleton files were found.' }
$zip = Join-Path $env:OUTDIR 'morrowind-skeleton.zip'
Compress-Archive -Path (Join-Path $stage '*') -DestinationPath $zip -Force
Remove-Item -LiteralPath $stage -Recurse -Force
Write-Host ("Done: {0} ({1} of 4 files)" -f $zip, $found)
