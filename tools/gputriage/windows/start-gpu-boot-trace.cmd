@echo off
rem One-shot early-boot DxgKrnl trace for a GPU reset that occurs before SSH.
rem Base + GPU-scheduler keywords are sufficient for context ownership,
rem preemption, fence, flip, and TDR events.  Do not enable every keyword here:
rem a one-minute all-keyword trace is ~380 MiB and takes minutes to decode.
rem The circular cap prevents an unattended diagnostic boot from filling disk.
logman stop AuroraGpuBootTrace -ets >nul 2>&1
del /q C:\aurora\gpu-boot.etl >nul 2>&1
logman create trace AuroraGpuBootTrace -o C:\aurora\gpu-boot.etl -f bincirc -max 128 -p Microsoft-Windows-DxgKrnl 0x8001 0xff -ets >C:\aurora\gpu-boot-trace-start.log 2>&1
