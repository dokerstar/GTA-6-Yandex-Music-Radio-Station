@echo off
chcp 65001 >nul
setlocal EnableExtensions EnableDelayedExpansion
title Установка GTA 6 Yandex Music Radio Station
cd /d "%~dp0"

echo.
echo  ============================================
echo   Установка GTA 6 Yandex Music Radio Station
echo  ============================================
echo.

if not exist "%~dp0gta6-custom-radio.asi" (
    echo  [Ошибка] Рядом с install.bat нет файла gta6-custom-radio.asi.
    echo  Распакуйте весь архив в одну папку и запустите install.bat снова.
    echo.
    pause
    exit /b 1
)

call :check_game
if "!GAME_RUNNING!"=="1" goto :running

set "TARGET=%LOCALAPPDATA%\vodka-continued\plugins"
if exist "!TARGET!\." goto :found
set "TARGET=%LOCALAPPDATA%\VODKA\plugins"
if exist "!TARGET!\." goto :found
set "TARGET=%LOCALAPPDATA%\AmericasLauncher\sources\vodka\target\release\plugins"
if exist "!TARGET!\." goto :found

echo  Папка plugins лаунчера AmericasLauncher не найдена автоматически:
echo  !TARGET!
echo.
:ask
set "TARGET="
set /p "TARGET=Введите путь к папке plugins вашей игры: "
if not defined TARGET goto :ask
set "TARGET=!TARGET:"=!"
if not exist "!TARGET!\." (
    echo  Такой папки нет: !TARGET!
    choice /c YN /n /m "  Создать её? [Y - да, N - указать другой путь] "
    if errorlevel 2 goto :ask
    mkdir "!TARGET!" 2>nul
    if not exist "!TARGET!\." (
        echo  Не удалось создать папку.
        goto :ask
    )
)

:found
echo  Папка установки: !TARGET!
echo.

call :check_game
if "!GAME_RUNNING!"=="1" goto :running

copy /y "%~dp0gta6-custom-radio.asi" "!TARGET!\." >nul
if errorlevel 1 goto :copyfail
rem Windows file copies such as "gta6-custom-radio (1).asi" would load a second radio plugin.
if exist "!TARGET!\gta6-custom-radio (1).asi" (
    call :disable_duplicate
    if errorlevel 1 goto :duplicatefail
)
if exist "%~dp0gta6-custom-radio\" (
    xcopy "%~dp0gta6-custom-radio" "!TARGET!\gta6-custom-radio\." /e /i /y /q >nul
    if errorlevel 1 goto :copyfail
)
if exist "%~dp0LICENSE" copy /y "%~dp0LICENSE" "!TARGET!\LICENSE" >nul

echo  Готово! Мод установлен.
echo  Запустите трек в Яндекс Музыке, зайдите в игру, сядьте в машину
echo  и выберите на радиоколесе станцию «Яндекс Музыка».
echo.
pause
exit /b 0

:running
echo  [Внимание] Игра сейчас запущена (vodka.exe).
echo  Закройте игру и запустите install.bat снова.
echo.
pause
exit /b 2

:duplicatefail
echo  [Ошибка] Не удалось отключить вторую копию мода: !TARGET!\gta6-custom-radio (1).asi
echo  Закройте игру и запустите install.bat снова.
echo.
pause
exit /b 1

:copyfail
echo  [Ошибка] Не удалось скопировать файлы. Проверьте права доступа к папке:
echo  !TARGET!
echo.
pause
exit /b 1

:check_game
set "GAME_RUNNING=0"
tasklist /fi "imagename eq vodka.exe" 2>nul | find /i "vodka.exe" >nul && set "GAME_RUNNING=1"
exit /b 0

:disable_duplicate
set "DISABLED=gta6-custom-radio (1).asi.disabled"
set "DISABLED_N=1"
:disable_duplicate_find
if not exist "!TARGET!\!DISABLED!" goto :disable_duplicate_rename
set /a DISABLED_N+=1
if !DISABLED_N! GTR 100 exit /b 1
set "DISABLED=gta6-custom-radio (1).asi.disabled-!DISABLED_N!"
goto :disable_duplicate_find
:disable_duplicate_rename
ren "!TARGET!\gta6-custom-radio (1).asi" "!DISABLED!" >nul 2>&1
if errorlevel 1 exit /b 1
if exist "!TARGET!\gta6-custom-radio (1).asi" exit /b 1
echo  Вторая копия мода отключена: !DISABLED!
exit /b 0
