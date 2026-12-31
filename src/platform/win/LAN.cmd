@echo off
setlocal
cd /d "%~dp0..\..\..\bin" || exit /b 1
set "NFS4_HOST="
set "NFS4_JOIN="
echo Need for Speed High Stakes - Multiplayer
echo Use the same room name on both computers. Rooms can be publicly listed.
echo The host sets up the race. Each driver uses player 1 controls.
choice /c HJ /m "Host or Join"
if errorlevel 3 exit /b 1
if errorlevel 2 goto join
set "NFS4_HOST=High Stakes"
set /p "NFS4_HOST=Host room [High Stakes], up to 32 English letters, digits or spaces: "
goto play
:join
set "NFS4_JOIN=High Stakes"
set /p "NFS4_JOIN=Join room [High Stakes], up to 32 English letters, digits or spaces: "
:play
NFS4.exe
if errorlevel 1 pause
