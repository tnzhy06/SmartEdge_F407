# SmartEdge_F407 PC Host one-file EXE build script (PyInstaller)
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot

Write-Host "[1/2] Syncing dev dependencies (including PyInstaller)..." -ForegroundColor Cyan
uv sync --dev
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "[2/2] Building SmartEdge_Host.exe ..." -ForegroundColor Cyan
uv run pyinstaller `
  --noconfirm `
  --clean `
  --onefile `
  --windowed `
  --name "SmartEdge_Host" `
  --paths "src" `
  --exclude-module "pyqtgraph.examples" `
  --exclude-module "pyqtgraph.opengl" `
  --exclude-module "PySide6.QtWebEngineCore" `
  --exclude-module "PySide6.QtWebEngineWidgets" `
  --exclude-module "PySide6.QtWebEngineQuick" `
  --exclude-module "PySide6.QtWebChannel" `
  --exclude-module "PySide6.QtPdf" `
  --exclude-module "PySide6.QtPdfWidgets" `
  --exclude-module "PySide6.QtQuick" `
  --exclude-module "PySide6.QtQuickWidgets" `
  --exclude-module "PySide6.QtQml" `
  --exclude-module "PySide6.QtMultimedia" `
  --exclude-module "PySide6.QtMultimediaWidgets" `
  --exclude-module "PySide6.Qt3DCore" `
  --exclude-module "PySide6.Qt3DRender" `
  --exclude-module "PySide6.QtCharts" `
  --exclude-module "PySide6.QtDataVisualization" `
  --exclude-module "PySide6.QtDesigner" `
  --exclude-module "PySide6.QtHelp" `
  --exclude-module "PySide6.QtPositioning" `
  --exclude-module "PySide6.QtLocation" `
  --exclude-module "PySide6.QtSensors" `
  --exclude-module "PySide6.QtTextToSpeech" `
  --exclude-module "PySide6.QtBluetooth" `
  --exclude-module "PySide6.QtNfc" `
  --exclude-module "tkinter" `
  "src/smartedge_host/main.py"

if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
Write-Host "Build completed: $PSScriptRoot\dist\SmartEdge_Host.exe" -ForegroundColor Green
