# Lanceur Windows autonome pour la Console Web GatewaySEM6000 (Jalon 1)
$ErrorActionPreference = "Stop"
Set-Location -Path $PSScriptRoot

$VenvPython = Join-Path $PSScriptRoot ".venv\Scripts\python.exe"

if (-not (Test-Path $VenvPython)) {
    Write-Host "[1/2] Creation de l'environnement virtuel Python local (webapp\.venv)..." -ForegroundColor Cyan
    $BasePy = $null
    $PioPy = "$env:USERPROFILE\.platformio\penv\Scripts\python.exe"
    if (Test-Path $PioPy) {
        $BasePy = $PioPy
    } else {
        $CmdPy = Get-Command python -ErrorAction SilentlyContinue
        if ($CmdPy -and ($CmdPy.Source -notlike "*WindowsApps*")) {
            $BasePy = $CmdPy.Source
        }
    }
    if (-not $BasePy) {
        Write-Error "Aucun interpreteur Python 3 reel trouve (ni dans PlatformIO, ni hors stub WindowsApps)."
        exit 1
    }
    & $BasePy -m venv .venv
    & $VenvPython -m pip install --upgrade pip
    & $VenvPython -m pip install -r requirements.txt
}

$Port = if ($env:SEM_HTTP_PORT) { $env:SEM_HTTP_PORT } else { "8090" }
$BindHost = if ($env:SEM_HTTP_HOST) { $env:SEM_HTTP_HOST } else { "0.0.0.0" }
Write-Host ""
Write-Host "=========================================================================" -ForegroundColor Green
Write-Host " GatewaySEM6000 - Console Web prete sur : http://127.0.0.1:$Port" -ForegroundColor Green
Write-Host " Ecoute reseau active ($BindHost`:$Port) pour les mises a jour OTA ESP32" -ForegroundColor Cyan
Write-Host " (Ctrl+C pour arreter proprement le serveur)" -ForegroundColor Yellow
Write-Host "=========================================================================" -ForegroundColor Green
Write-Host ""

& $VenvPython -m uvicorn app:app --host $BindHost --port $Port
