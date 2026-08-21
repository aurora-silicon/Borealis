@echo off
rem SPDX-License-Identifier: MIT
rem
rem One guest script for every driver catalog, replacing thirteen copies that
rem differed only in the name of the tag they looked for.
rem
rem It walks the attached volumes and, for each stage disk it finds, runs that
rem stage's catalog entry point and records the exit code beside it. MakeCat has
rem to run on Windows; booting one VM per driver did not. Every stage is its own
rem removable disk on the same VM, so N drivers cost one boot.
setlocal EnableExtensions EnableDelayedExpansion

wpeinit
set "FOUND=0"

for %%D in (C D E F G H I J K L M N O P Q R S T U V W X Y Z) do (
    set "MEDIA=%%D:\"
    set "ISSTAGE="
    if exist "%%D:\NTASI-CATALOG-STAGE.TAG" set "ISSTAGE=1"
    rem Stages sealed before this script carry a per-driver tag instead.
    for %%T in ("%%D:\NTASI-APPLE-*-STAGE.TAG") do if exist "%%~fT" set "ISSTAGE=1"

    if defined ISSTAGE (
        set "FOUND=1"
        if not exist "!MEDIA!results" mkdir "!MEDIA!results"
        rem Likewise, those stages name their entry point after the driver.
        set "ENTRY="
        if exist "!MEDIA!make-catalog.cmd" set "ENTRY=!MEDIA!make-catalog.cmd"
        if not defined ENTRY for %%E in ("!MEDIA!make-*-catalog.cmd") do set "ENTRY=%%~fE"
        if defined ENTRY (
            call "!ENTRY!" "!MEDIA!" > "!MEDIA!results\make-catalog.log" 2>&1
            echo !ERRORLEVEL!> "!MEDIA!results\catalog-winpe.result"
        ) else (
            echo 21> "!MEDIA!results\catalog-winpe.result"
        )
    )
)

if "%FOUND%"=="0" (
    rem No stage disk reached the guest at all. That is a failure of the run,
    rem not of any one driver, so there is no per-stage result to write.
    echo 20>X:\ntasi-catalog.result
)

wpeutil shutdown
exit /b 0
