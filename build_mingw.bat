@echo off
rem AutoTranslate: сборка MinGW-w64 (g++ должен быть в PATH).
rem -mwindows — GUI-подсистема без консоли, -municode — Unicode-точка входа wWinMain.
g++ -O2 -std=c++17 -mwindows -municode main.cpp -lwinhttp -luser32 -lshell32 -o translator.exe
if errorlevel 1 exit /b 1
echo Built: translator.exe
