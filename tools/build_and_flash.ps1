param(
    [string]$Port = "",
    [switch]$CompileOnly,
    [switch]$Monitor,
    [switch]$EraseFlash
)

$ErrorActionPreference = "Stop"
$cli = "$env:LOCALAPPDATA\arduino-cli\arduino-cli.exe"
$root = Split-Path -Parent $PSScriptRoot
$sketch = Join-Path $root "firmware"
$buildDir = Join-Path $root "build"

# Waveshare ESP32-S3-Touch-LCD-1.83: ESP32-S3R8, 16MB Flash (QIO), 8MB OPI PSRAM, USB CDC On Boot
$fqbn = "esp32:esp32:esp32s3:USBMode=hwcdc,CDCOnBoot=cdc,FlashSize=16M,PartitionScheme=app3M_fat9M_16MB,PSRAM=opi,FlashMode=qio,CPUFreq=240"

Write-Host "=== Compiling Muse Pin firmware ===" -ForegroundColor Cyan
Write-Host "FQBN: $fqbn"
& $cli compile --fqbn $fqbn --output-dir $buildDir $sketch
if ($LASTEXITCODE -ne 0) { throw "Compilation failed!" }
Write-Host "=== Compilation succeeded! ===" -ForegroundColor Green

if ($CompileOnly) { exit 0 }

if (-not $Port) {
    $ports = [System.IO.Ports.SerialPort]::GetPortNames()
    if ($ports.Count -eq 0) {
        throw "No COM port detected! Please press PWR (or hold BOOT while re-plugging USB-C) on the ESP32-S3 and re-run."
    }
    $Port = $ports[0]
    Write-Host "Auto-detected COM port: $Port" -ForegroundColor Yellow
}

if ($EraseFlash) {
    Write-Host "=== Erasing flash on $Port ===" -ForegroundColor Yellow
    & $cli upload --fqbn $fqbn --port $Port --input-dir $buildDir --upload-field "erase_flash=true" 2>$null
}

Write-Host "=== Flashing Muse Pin to $Port ===" -ForegroundColor Cyan
& $cli upload --fqbn $fqbn --port $Port --input-dir $buildDir
if ($LASTEXITCODE -ne 0) { throw "Upload failed!" }
Write-Host "=== Flash succeeded! ===" -ForegroundColor Green

if ($Monitor) {
    Write-Host "=== Opening Serial Monitor ($Port @ 115200) ===" -ForegroundColor Cyan
    & $cli monitor --port $Port --config baudrate=115200
}
