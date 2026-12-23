<# Downloads and runs the Growtopia installer from a folder without Turkish
   characters. The installer is an ANSI NSIS build: on an account like
   "ağaç" it cannot open itself from C:\Users\ağaç\Downloads (the ANSI API
   spells that path C:\Users\agaç\..., which does not exist) and stops with
   "NSIS Error". From C:\GTSetup, with TEMP pointing there too, it works.
   Usage: update_growtopia.bat [installer URL or an already downloaded installer]
   Without a URL the link of the last "UPDATE REQUIRED" screen is read from
   the game's log.txt. #>
$ErrorActionPreference = 'Stop'
$dir = 'C:\GTSetup'
New-Item -ItemType Directory -Force -Path $dir, "$dir\tmp" | Out-Null

$url = $args[0]
$exe = Join-Path $dir 'GrowtopiaInstaller.exe'
if ($url -and (Test-Path -LiteralPath $url)) {
    Write-Host "Copying $url to $exe"
    Copy-Item -LiteralPath $url -Destination $exe -Force
    $url = $null; $local = $true
}
if (-not $url -and -not $local) {
    $logs = @("$env:LOCALAPPDATA\Growtopia\log.txt") +
            (Get-ChildItem C:\Users -Directory -ErrorAction SilentlyContinue | ForEach-Object { Join-Path $_.FullName 'AppData\Local\Growtopia\log.txt' })
    foreach ($l in $logs) {
        if (Test-Path -LiteralPath $l) {
            $m = Select-String -LiteralPath $l -Pattern 'https://\S+?GrowtopiaInstaller\.exe' | Select-Object -Last 1
            if ($m) { $url = $m.Matches[0].Value; break }
        }
    }
}
if (-not $url -and -not $local) { Write-Host 'No installer link found. Click "Download Latest Version" in the game once, or pass the link.'; exit 1 }

if (-not $local) {
    Write-Host "Downloading $url"
    $ErrorActionPreference = 'Continue'   # curl writes its progress to stderr
    & curl.exe -L --fail -C - -o $exe $url
    if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 33) { Write-Host "Download failed ($LASTEXITCODE). Run again to resume."; exit 1 }
}

Get-Process Growtopia -ErrorAction SilentlyContinue | Stop-Process -Force
$env:TEMP = "$dir\tmp"; $env:TMP = "$dir\tmp"
Write-Host 'Starting the installer'
Start-Process -FilePath $exe -WorkingDirectory $dir -Wait

<# The installer writes to C:\Users\ağaç\AppData\Local\Growtopia, but the game
   (ANSI) reads its files from C:\Users\agaç\AppData\Local\Growtopia. Left
   there, the old fonts/interface made the new game draw no chat text at all
   (19.12: "ShowLogLines not found", new font_*_0.rttex missing). The new
   files are copied over; save.dat, cache and log.txt stay. #>
$new = Join-Path $env:LOCALAPPDATA 'Growtopia'
$enc = [Text.Encoding]::Default
$ansi = $enc.GetString($enc.GetBytes($new))
if ($ansi -ne $new -and (Test-Path -LiteralPath $ansi) -and (Test-Path -LiteralPath (Join-Path $new 'Growtopia.exe'))) {
    Write-Host "Copying the new game files to $ansi"
    Get-ChildItem -LiteralPath $new | Copy-Item -Destination $ansi -Recurse -Force
}
Write-Host 'Done. Start the proxy again.'
