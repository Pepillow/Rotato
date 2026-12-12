@echo off
rem Uso: compilar.bat "C:\ruta\al\Blackmagic DeckLink SDK\Win\include"
rem Ejecutar desde "Developer Command Prompt for VS 2022" (o x64 Native Tools).
if "%~1"=="" (
  echo Uso: compilar.bat "C:\ruta\al\SDK\Win\include"
  exit /b 1
)
cmake -B build -G "Visual Studio 17 2022" -A x64 -DDECKLINK_SDK_DIR="%~1" || exit /b 1
cmake --build build --config Release || exit /b 1
echo.
echo Listo: build\Release\multiview.exe
