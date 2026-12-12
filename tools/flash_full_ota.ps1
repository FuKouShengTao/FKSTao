#!/usr/bin/env pwsh
<#
.SYNOPSIS
  用全量 OTA 包（固件 + 前端）无线升级 ESP32-FKSTao。

.DESCRIPTION
  向设备的 /api/ota_all 接口 POST 全量包，设备会先写 app 分区再写 spiffs 分区，然后重启。
  前提：设备上跑的固件必须已经包含 /api/ota_all（beta 5.1 及以后）。
  如果还是 beta 5.0，会返回 404 —— 先按 README 用 USB 刷一次。

.EXAMPLE
  .\flash_full_ota.ps1
  .\flash_full_ota.ps1 -Target 192.168.4.1
  .\flash_full_ota.ps1 -Target fkstao.local -Token esp32 -File ..\FKSTao_beta5.1_full.bin
#>
param(
  [string]$Target = 'fkstao.local',
  [string]$Token  = 'esp32',
  [string]$File   = (Join-Path $PSScriptRoot '..\FKSTao_beta5.1_full.bin'),
  [int]$TimeoutSec = 300
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

if (-not (Test-Path $File)) { throw "找不到全量包: $File" }
$bin = Get-Item $File
$bytes = [System.IO.File]::ReadAllBytes($bin.FullName)

if ($bytes.Length -lt 12) { throw "文件太小，不是全量包" }
$magic = [System.Text.Encoding]::ASCII.GetString($bytes, 0, 4)
if ($magic -ne 'FKFS') {
  throw "不是全量包（magic='$magic'，应为 'FKFS'）。单固件包请在 OTA 网页用「上传 firmware.bin」。"
}
$fwLen = [BitConverter]::ToUInt32($bytes, 4)
$fsLen = [BitConverter]::ToUInt32($bytes, 8)

Write-Host "全量包   $($bin.Name)" -ForegroundColor Cyan
Write-Host ("  固件   {0:N0} B" -f $fwLen)
Write-Host ("  前端   {0:N0} B" -f $fsLen)
Write-Host ("  总计   {0:N0} B  ({1:N2} MB)" -f $bytes.Length, ($bytes.Length / 1MB))

$url = "http://$Target/api/ota_all?token=$([uri]::EscapeDataString($Token))"
Write-Host "`nPOST $url" -ForegroundColor Cyan
Write-Host "上传中（设备会先写固件再写前端，约 20-60 秒）…" -ForegroundColor Yellow

$sw = [System.Diagnostics.Stopwatch]::StartNew()
try {
  $resp = Invoke-WebRequest -Uri $url -Method POST `
            -Body $bytes `
            -ContentType 'application/octet-stream' `
            -TimeoutSec $TimeoutSec -UseBasicParsing
  $sw.Stop()
  Write-Host "`n[HTTP $($resp.StatusCode)] $($resp.Content)" -ForegroundColor Green
  Write-Host ("耗时 {0:N1} 秒，平均 {1:N0} KB/s" -f $sw.Elapsed.TotalSeconds,
             ($bytes.Length / 1KB / $sw.Elapsed.TotalSeconds))
  Write-Host "`n设备将在 2 秒后重启。等 ~15 秒后打开 http://$Target/ 确认版本。" -ForegroundColor Green
} catch {
  $sw.Stop()
  $msg = $_.Exception.Message
  if ($_.Exception.Response) {
    try {
      $sr = New-Object System.IO.StreamReader($_.Exception.Response.GetResponseStream())
      $body = $sr.ReadToEnd()
      Write-Host "`n[失败] $msg" -ForegroundColor Red
      Write-Host "响应体: $body" -ForegroundColor Red
    } catch { Write-Host "`n[失败] $msg" -ForegroundColor Red }
  } else {
    Write-Host "`n[失败] $msg" -ForegroundColor Red
    Write-Host "检查：① 设备是否在线 ② 是否同网段 ③ token 是否正确" -ForegroundColor Yellow
  }
  Write-Host "`n注意：如果提示 404，说明设备固件还没有 /api/ota_all（beta 5.0 或更早），" -ForegroundColor Yellow
  Write-Host "      需要先用 USB 刷一次：python -m platformio run -e esp32dev -t upload -t uploadfs" -ForegroundColor Yellow
  exit 1
}
