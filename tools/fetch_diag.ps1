<#
.SYNOPSIS
  Rapatrie en 1 commande le bundle complet de diagnostic JSON (BKL-013) depuis la Console Web GatewaySEM6000
  sur le Raspberry Pi 4 (par défaut http://192.168.2.38:8090/api/diagnostics/bundle) vers diagnostics/.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File .\tools\fetch_diag.ps1 -User 'admin' -Password 'secret'
#>
param(
    [string]$HostIp = "192.168.2.38",
    [int]$Port = 8090,
    [string]$User = "",
    [string]$Password = ""
)

$ErrorActionPreference = "Stop"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8

$ProjectRoot = Split-Path -Parent $PSScriptRoot
$EnvFile = Join-Path $ProjectRoot "webapp\.env"
$OutDir = Join-Path $ProjectRoot "diagnostics"

if (-not (Test-Path $OutDir)) {
    New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
}

# Lecture automatique des identifiants HTTP Basic dans webapp\.env local si présents
if (Test-Path $EnvFile) {
    foreach ($line in Get-Content $EnvFile -Encoding UTF8) {
        $t = $line.Trim()
        if ($t.StartsWith("#") -or (-not $t.Contains("="))) { continue }
        $parts = $t.Split("=", 2)
        $k = $parts[0].Trim()
        $v = $parts[1].Trim().Trim('"').Trim("'")
        if ($k -eq "SEM_WEB_USER" -and -not $User) { $User = $v }
        if ($k -eq "SEM_WEB_PASSWORD" -and -not $Password) { $Password = $v }
    }
}

$Headers = @{}
if ($Password) {
    if (-not $User) { $User = "admin" }
    $Pair = "${User}:${Password}"
    $B64 = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($Pair))
    $Headers["Authorization"] = "Basic $B64"
}

$Url = "http://${HostIp}:${Port}/api/diagnostics/bundle"
Write-Host "Recuperation du bundle diagnostic depuis $Url ..." -ForegroundColor Cyan

# Décodage explicite UTF-8 des octets HTTP (évite le décodage ISO-8859-1 par défaut de Windows PowerShell 5.1)
$Resp = Invoke-WebRequest -Uri $Url -Headers $Headers -Method Get -UseBasicParsing -TimeoutSec 15
$RawBytes = $Resp.RawContentStream.ToArray()
$JsonUtf8 = [System.Text.Encoding]::UTF8.GetString($RawBytes)
$Bundle = $JsonUtf8 | ConvertFrom-Json

$Ts = Get-Date -Format "yyyyMMdd_HHmmss"
$TimestampedPath = Join-Path $OutDir "diag_${Ts}.json"
$LatestPath = Join-Path $OutDir "latest_bundle.json"

# Sauvegarde du JSON brut UTF-8 original bien indenté
$PrettyJson = $Bundle | ConvertTo-Json -Depth 14
[System.IO.File]::WriteAllText($TimestampedPath, $PrettyJson, [System.Text.UTF8Encoding]::new($false))
[System.IO.File]::WriteAllText($LatestPath, $PrettyJson, [System.Text.UTF8Encoding]::new($false))

Write-Host ""
Write-Host "=================================================================" -ForegroundColor Green
Write-Host " GatewaySEM6000 - Rapport Sante & Sondes ($($Bundle.generated_at))" -ForegroundColor Green
Write-Host "=================================================================" -ForegroundColor Green
Write-Host " Statut Global Invariants : $($Bundle.invariants.overall_status) ($($Bundle.invariants.ok_count) OK / $($Bundle.invariants.warn_count) WARN / $($Bundle.invariants.alert_count) ALERT)"
foreach ($c in $Bundle.invariants.checks) {
    Write-Host "   [$($c.status)] $($c.title) : $($c.summary_fr)"
}
Write-Host "-----------------------------------------------------------------"
Write-Host " Fichier sauvegarde : $LatestPath" -ForegroundColor Yellow
Write-Host " (Archive horodatee : $TimestampedPath)"
