# Copyright (c) 2026 Tofu SenseCAP Watcher Contributors
# SPDX-License-Identifier: Apache-2.0
# Instant rollback helper: restores stock 1.0.0+g9fc4b306 app + otadata on COM15
# without touching NVS (0x11000-0x1CFFF), so pairing/Wi-Fi/token remain intact.

param(
    [Parameter(Mandatory = $true)]
    [string]$StockDir,
    [string]$Port = "COM15"
)

$ErrorActionPreference = "Stop"

if ($Port.ToUpper() -eq "COM14") {
    throw "REFUSED: COM14 is the Himax WiseEye2 camera core. Flash ESP32-S3 on COM15 only!"
}

$Dir = Split-Path -Parent $MyInvocation.MyCommand.Path
$Paced = Join-Path $Dir "paced_esptool.py"
$OtaData = Join-Path $StockDir "ota_data_initial.bin"
$AppBin = Join-Path $StockDir "muse-gadget.bin"

foreach ($f in @($Paced, $OtaData, $AppBin)) {
    if (-not (Test-Path $f)) { throw "Missing required file: $f" }
}

$Log = Join-Path $Dir "rollback_com15.log"
Write-Host "==> Rolling back $Port to stock firmware from $StockDir (NVS untouched)..."
python $Paced --chip esp32s3 -p $Port -b 115200 --before default-reset --after no-reset write-flash --flash-mode dio --flash-freq 80m --flash-size 32MB 0x1d000 $OtaData 0x20000 $AppBin 2>&1 | Tee-Object -FilePath $Log
$rc = $LASTEXITCODE
$verified = (Select-String -Path $Log -Pattern "Hash of data verified").Count
if ($rc -ne 0 -or $verified -lt 2) {
    throw "ROLLBACK FAILED (exit=$rc, verified=$verified/2). Chip was NOT reset — check $Log."
}
Write-Host "==> Verified $verified/2 regions! Resetting ESP32-S3..."
python $Paced --chip esp32s3 -p $Port -b 115200 --before no-reset --after hard-reset chip-id | Out-Null
Write-Host "==> Rollback complete! Stock MuseGadget-11B638 should boot with existing pairing & Wi-Fi."
