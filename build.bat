@echo off
setlocal EnableDelayedExpansion

:: SPECTRA build script for Windows
:: Requires MinGW GCC (auto-detected)

set MINGW_PATH=C:\ProgramData\mingw64\mingw64\bin
set PATH=%MINGW_PATH%;%PATH%

where gcc >nul 2>&1
if errorlevel 1 (
    echo [ERROR] gcc not found. Checked %MINGW_PATH%
    echo Install MinGW or add GCC to your PATH.
    exit /b 1
)

echo [SPECTRA] Building spectra.exe...

:: Compression library detection.
:: zlib  -- ships with MinGW; header in include/ or x86_64.../include/
:: libbz2 -- lives in the opt/ subtree installed alongside Python
:: Missing library -> function registered but returns a helpful runtime error.

set "COMP_DEFS="
set "COMP_INC="
set "COMP_LIB="

:: --- zlib ---
set "ZLIB_H=%MINGW_PATH%\..\include\zlib.h"
if not exist "!ZLIB_H!" set "ZLIB_H=%MINGW_PATH%\..\x86_64-w64-mingw32\include\zlib.h"
if exist "!ZLIB_H!" (
    set "COMP_DEFS=!COMP_DEFS! -DSPECTRA_HAVE_ZLIB"
    set "COMP_LIB=!COMP_LIB! -lz"
    echo [OK] zlib detected
) else (
    echo [WARN] zlib.h not found -- bytes.gunzip will return error at runtime
)

:: --- libbz2 ---
set "BZ2_OPT=%MINGW_PATH%\..\opt"
if exist "!BZ2_OPT!\include\bzlib.h" (
    set "COMP_DEFS=!COMP_DEFS! -DSPECTRA_HAVE_BZ2"
    set "COMP_INC=!COMP_INC! -I!BZ2_OPT!\include"
    set "COMP_LIB=!COMP_LIB! -L!BZ2_OPT!\lib -lbz2"
    echo [OK] libbz2 detected
    if exist "!BZ2_OPT!\bin\libbz2-1.dll" (
        copy /Y "!BZ2_OPT!\bin\libbz2-1.dll" . >nul 2>&1
        echo [OK] libbz2-1.dll copied alongside spectra.exe
    )
) else (
    echo [WARN] bzlib.h not found -- bytes.bunzip2 will return error at runtime
)

:: Compile specton.c without -mavx2.
:: The Windows x64 ABI only guarantees 16-byte stack alignment, but AVX2 ymm
:: register spills to the stack use vmovdqa (aligned 32-byte store), which
:: requires 32-byte alignment.  MinGW GCC caps -mpreferred-stack-boundary at 4
:: (16 bytes) so we cannot force 32-byte alignment via compiler flags.
:: The scalar fallback in specton.c is correct and portable.
if not exist build mkdir build
gcc -std=c99 -O2 -Iruntime -c runtime/specton.c -o build/specton.o 2>&1
if errorlevel 1 (
    echo [ERROR] specton.c compile failed.
    exit /b 1
)

gcc ^
  src/ast.c ^
  src/bigint.c ^
  src/lexer.c ^
  src/parser.c ^
  src/value.c ^
  src/env.c ^
  src/utf8.c ^
  src/interpreter.c ^
  src/builtins.c ^
  src/modules.c ^
  src/repl.c ^
  src/simulator.c ^
  src/opcode.c ^
  src/compiler_bc.c ^
  src/vm.c ^
  src/typechecker.c ^
  src/codegen.c ^
  src/codegen_wasm.c ^
  src/main.c ^
  src/capability.c ^
  src/spsig.c ^
  src/trust.c ^
  src/ed25519.c ^
  src/wave_natives.c ^
  src/lsp.c ^
  src/debugger.c ^
  src/audit.c ^
  src/thread_pool.c ^
  src/mod_stdlib.c ^
  src/mod_bytes.c ^
  src/mod_xml.c ^
  src/mod_html.c ^
  build/specton.o ^
  runtime/tensor.c ^
  runtime/memory.c ^
  runtime/neural.c ^
  runtime/sqlite3.c ^
  -Isrc -Iruntime !COMP_INC! ^
  -o spectra.exe ^
  -Wl,--stack,134217728 ^
  -lm -lwininet -lcredui -lpthread -lbcrypt -lws2_32 !COMP_DEFS! !COMP_LIB! -O2 -std=c99 2>&1

if errorlevel 1 (
    echo [ERROR] Build failed.
    exit /b 1
)

echo [OK] Built spectra.exe
for %%F in (spectra.exe) do echo [OK] Size: %%~zF bytes

:: Copy registry alongside the binary
if not exist build\registry mkdir build\registry
copy /Y registry\packages.json build\registry\packages.json >nul
echo [OK] Copied registry/packages.json to build/registry/

if "%1"=="test" goto :test
goto :end

:test
echo.
echo [SPECTRA] Running runtime tests...
gcc -std=c99 -O2 -Iruntime -c runtime/specton.c -o build/specton.o 2>&1
if errorlevel 1 ( echo [ERROR] specton.c test compile failed. & exit /b 1 )
gcc -std=c99 -O2 -Wall -Iruntime ^
  tests/test_runtime.c ^
  build/specton.o ^
  runtime/tensor.c ^
  runtime/memory.c ^
  -lm -o build/test_runtime.exe 2>&1
if errorlevel 1 (
    echo [ERROR] Test build failed.
    exit /b 1
)
build\test_runtime.exe

:end
endlocal
