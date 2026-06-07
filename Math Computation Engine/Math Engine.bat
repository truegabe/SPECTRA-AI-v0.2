@echo off
setlocal
cd /d "%~dp0"
chcp 65001 >nul 2>&1
title Math Computation Engine

echo.
echo  ============================================================
echo    MATH COMPUTATION ENGINE  --  Pure SPECTRA
echo  ============================================================
echo    solve   ^<equation^>     e.g.  solve x^2 + 5x + 6 = 0
echo    diff    ^<expr^>         e.g.  diff x^3
echo    integrate ^<expr^>       e.g.  integrate x^2
echo    factor / expand / simplify / eval
echo    steps on^|off           show the derivation
echo    quit
echo  ============================================================
echo.

if not exist "..\spectra.exe" (
    echo ERROR: spectra.exe not found in parent folder.
    pause & exit /b 1
)

"..\spectra.exe" math_engine.sp
pause
