param(
    [string]$Ip = "192.168.1.78",
    [string]$Bin = ".\build\doorbell_demo.bin",
    [int]$TimeoutSec = 120,
    [switch]$SkipStatusWait
)

$ErrorActionPreference = "Stop"

function Get-StatusJson {
    param([string]$Url)
    $json = & curl.exe -k -s --fail $Url
    if (-not $json) {
        throw "Failed to get OTA status from $Url"
    }
    return $json | ConvertFrom-Json
}

$binPath = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot $Bin))
if (-not (Test-Path $binPath)) {
    throw "Firmware not found: $binPath"
}

$baseUrl = "https://$Ip"
$statusUrl = "$baseUrl/ota/status"
$uploadUrl = "$baseUrl/ota/upload"

$before = Get-StatusJson -Url $statusUrl
Write-Host "Before update: $($before.running_label) version=$($before.version) addr=$($before.running_address)"
Write-Host "Uploading $binPath to $uploadUrl"

$uploadBody = & curl.exe -k -sS --fail -X POST -H "Content-Type: application/octet-stream" -H ("X-Filename: " + [System.IO.Path]::GetFileName($binPath)) --data-binary ("@$binPath") $uploadUrl
Write-Host $uploadBody

if ($SkipStatusWait) {
    exit 0
}

Write-Host "Waiting for reboot and new OTA status..."
$deadline = (Get-Date).AddSeconds($TimeoutSec)
do {
    Start-Sleep -Seconds 2
    try {
        $after = Get-StatusJson -Url $statusUrl
        Write-Host "After update: $($after.running_label) version=$($after.version) addr=$($after.running_address)"
        exit 0
    } catch {
        Write-Host "Device not ready yet..."
    }
} while ((Get-Date) -lt $deadline)

throw "Timed out waiting for OTA status at $statusUrl"
