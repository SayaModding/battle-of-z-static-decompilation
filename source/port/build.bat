@echo off
rem Builds the game program from the code generate_game_code.py made from your own copy.
rem Run it in a "x64 Native Tools Command Prompt for VS 2022" with clang-cl, cmake and ninja on the PATH.
rem   build.bat <EBOOT.elf> <ps3recomp folder>
setlocal
if "%~2"=="" (echo Usage: build.bat ^<EBOOT.elf^> ^<ps3recomp folder^> & exit /b 1)
set "GAME=%~f1"
set "SDK=%~f2"
set "GAME=%GAME:\=/%"
set "SDK=%SDK:\=/%"
cd /d "%~dp0"
set "HERE=%CD:\=/%"
if not exist recompiled\ppu_recomp.h (echo Run generate\generate_game_code.py first. & exit /b 1)
rem Where the code of each SPU program ends, the header bytes to skip, and the asserts that return instead of halting.
set BOZ_SPU_CODE_END=615c4ce16059=0x23F80;4691497a7651=0x5E40;a26a2be4b53b=0xCDB0;dc083808fcbe=0x1150;fd6215f2f975=0x15DF0;d9ad1d0a16c5=0x16D70;46a84d90f55a=0xC1E0;7f0f9d9cef17=0xC8B0
set BOZ_SPU_SKIP=4691497a7651=0x20-0x60;a26a2be4b53b=0x20-0x60;dc083808fcbe=0x20-0x60;fd6215f2f975=0x20-0x60;d9ad1d0a16c5=0x20-0x60;46a84d90f55a=0x20-0x60;7f0f9d9cef17=0x20-0x60
set BOZ_SPU_HALT_RET=d9ad1d0a16c5=0x1478,0x1510,0x1698,0x1738;fd6215f2f975=0x13410,0x134A8,0x13630,0x136D0
set "J=%HERE%/spu/jobs"
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBOZ_FASTGEN=ON -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_LINKER=lld-link "-DPS3RECOMP_DIR=%SDK%" "-DRECOMP_DIR=%HERE%/recompiled" "-DPORT_SPU_INPUTS=%GAME%;%J%/cri_atom_job.elf;%J%/cri_atom_decoder_job.elf;%J%/axl_effect_tail_job.elf;%J%/battle_job_a.elf;%J%/battle_job_b.elf;%J%/axl_effect_draw_job_c.elf;%J%/axl_effect_draw_job_d.elf" || exit /b 1
cmake --build build
