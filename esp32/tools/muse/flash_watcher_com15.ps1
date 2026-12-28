# Copyright (c) 2026 Tofu SenseCAP Watcher Contributors
# SPDX-License-Identifier: Apache-2.0
# Safe paced flash helper for Seeed SenseCAP Watcher on Windows (ESP32-S3 on COM15).
# NEVER flashes COM14 (Himax WiseEye2 camera core) and NEVER erases NVS (0x11000-0x1CFFF).

param(
    [string]$Port = "COM15",
    [switch]$FullParts,
    [switch]$BackupNvs
)

$ErrorActionPreference = "Stop"

if ($Port.ToUpper() -eq "COM14") {
    throw "REFUSED: COM14 is the Himax WiseEye2 camera core. Flash ESP32-S3 on COM15 only!"
}

$Dir = Split-Path -Parent $MyInvocation.MyCommand.Path
$Paced = Join-Path $Dir "paced_esptool.py"
if (-not (Test-Path $Paced)) {
    throw "Missing paced_esptool.py beside this script."
}

if ($BackupNvs) {
    $ts = Get-Date -Format "yyyyMMdd-HHmmss"
    $nvsOut = Join-Path $Dir "backup-nvs-$ts.bin"
    Write-Host "==> Backing up NVS (0x11000, 48 KB) to $nvsOut (KEEP PRIVATE, NEVER COMMIT)..."
    python $Paced --chip esp32s3 -p $Port -b 115200 read-flash 0x11000 0xC000 $nvsOut
    if ($LASTEXITCODE -ne 0) { throw "NVS backup failed." }
}

$Log = Join-Path $Dir "flash_com15.log"
Push-Location $Dir
try {
    if ($FullParts) {
        Write-Host "==> Flashing all separate firmware parts (@flash_args) to $Port at 115200 (NVS at 0x11000 untouched)..."
        $expected = 4
        python $Paced --chip esp32s3 -p $Port -b 115200 --before default-reset --after no-reset write-flash "@flash_args" 2>&1 | Tee-Object -FilePath $Log
    } else {
        Write-Host "==> Flashing app + otadata (0x1d000 + 0x20000) to $Port at 115200 (preserves bootloader, partition table, and NVS pairing/Wi-Fi/token)..."
        $expected = 2
        python $Paced --chip esp32s3 -p $Port -b 115200 --before default-reset --after no-reset write-flash --flash-mode dio --flash-freq 80m --flash-size 32MB 0x1d000 ota_data_initial.bin 0x20000 muse-gadget.bin 2>&1 | Tee-Object -FilePath $Log
    }
    $rc = $LASTEXITCODE
    $verified = (Select-String -Path $Log -Pattern "Hash of data verified").Count
    if ($rc -ne 0 -or $verified -lt $expected) {
        throw "FLASH FAILED (exit=$rc, verified=$verified/$expected). Chip was NOT reset — check $Log and retry."
    }
    Write-Host "==> Verified $verified/$expected regions! Resetting ESP32-S3..."
    python $Paced --chip esp32s3 -p $Port -b 115200 --before no-reset --after hard-reset chip-id | Out-Null
    Write-Host "==> Done! Open serial on $Port (115200) to verify MuseGadget-11B638 boot."
} finally {
    Pop-Location
}
