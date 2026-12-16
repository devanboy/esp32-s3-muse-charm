param(
    [Parameter(Mandatory=$true)]
    [string]$DriveLetter
)

$ErrorActionPreference = "Stop"
$DriveLetter = $DriveLetter.TrimEnd(':', '\').ToUpper()
$vol = Get-Volume -DriveLetter $DriveLetter -ErrorAction Stop

Write-Host "Target volume: ${DriveLetter}: Label='$($vol.FileSystemLabel)' FS=$($vol.FileSystem) Size=$([math]::Round($vol.Size/1GB, 2)) GB" -ForegroundColor Cyan
if ($vol.FileSystem -ne "FAT32") {
    Write-Warning "Volume ${DriveLetter}: is formatted as $($vol.FileSystem)! ESP32 FatFs requires FAT32."
    Write-Host "For 64GB microSD cards, format as FAT32 first using Rufus / GUIFormat (FAT32 Format) before copying." -ForegroundColor Yellow
    exit 1
}

$root = Split-Path -Parent $PSScriptRoot
$src = Join-Path $root "sd_card_ready\muse"
$dst = "${DriveLetter}:\muse"

if (-not (Test-Path $src)) {
    throw "sd_card_ready\muse not found! Run python tools\generate_assets.py first."
}

Write-Host "Copying $src -> $dst ..." -ForegroundColor Cyan
if (Test-Path $dst) { Remove-Item -Recurse -Force $dst }
Copy-Item -Path $src -Destination $dst -Recurse -Force
Write-Host "Done! microSD card is ready for Muse Pin." -ForegroundColor Green
Get-ChildItem "$dst\anim" | Select-Object Name
Get-ChildItem "$dst\font" | Select-Object Name, Length
