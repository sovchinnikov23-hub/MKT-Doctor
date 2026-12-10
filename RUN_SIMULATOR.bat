@echo off
chcp 65001 >nul
cd /d "%~dp0"

where py >nul 2>nul
if %errorlevel%==0 (
    py -3 mkt_bms_sim.py
    goto end
)

where python >nul 2>nul
if %errorlevel%==0 (
    python mkt_bms_sim.py
    goto end
)

echo Python 3 не найден.
echo Установите Python 3 с https://www.python.org/downloads/windows/
echo При установке включите пункт Add Python to PATH.
pause

:end
if not "%errorlevel%"=="0" pause
