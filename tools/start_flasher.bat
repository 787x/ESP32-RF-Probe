@echo off
chcp 65001 >nul
setlocal
set "SCRIPT_DIR=%~dp0"
set "FLASHER=%SCRIPT_DIR%flasher.py"

where python >nul 2>nul
if errorlevel 1 (
    echo [错误] 未检测到 Python，请先安装 Python 3.10+ 或使用打包好的 RF-Probe-Flasher.exe。
    pause
    exit /b 1
)

python -c "import serial, esptool, tkinter" >nul 2>nul
if errorlevel 1 (
    echo [提示] 缺少运行依赖，请先执行：
    echo   python -m pip install pyserial esptool
    echo 或者直接运行独立打包版本 dist\RF-Probe-Flasher.exe。
    pause
    exit /b 1
)

python "%FLASHER%"
if errorlevel 1 (
    echo.
    echo [错误] 程序异常退出。
    pause
)
