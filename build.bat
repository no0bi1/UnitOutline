@echo off
setlocal
rem Native Windows build of UnitOutline.dll, mirroring UnitOutline.mk.
rem Needs Visual Studio's C++ tools (for the x86 environment) plus clang-cl and lld-link on PATH.

for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath`) do set VS=%%i
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" x86 || exit /b 1

set MH=MinHook_134
set CXXFLAGS=--target=i686-pc-windows-msvc /O1 /MT /EHsc /W3 -Wno-microsoft-cast /nologo /hotpatch /arch:SSE2 /fp:precise /std:c++17 /DWIN32_LEAN_AND_MEAN /D_X86_ /D_WIN32 /DNULL=0 %*  -imsvc %MH%\include

del /q *.obj *.dll *.lib *.exp *.pdb 2>nul
clang-cl %CXXFLAGS% /c UnitOutline.cpp /Fo:UnitOutline.obj || exit /b 1
for %%f in (%MH%\src\buffer %MH%\src\hook %MH%\src\trampoline %MH%\src\hde\hde32) do (
    clang-cl %CXXFLAGS% /c %%f.c /Fo:%%~nf.obj || exit /b 1
)
lld-link /NOLOGO /DLL /MACHINE:X86 /OPT:REF /OPT:ICF /SAFESEH /NXCOMPAT /OUT:UnitOutline.dll *.obj user32.lib kernel32.lib libcmt.lib || exit /b 1
endlocal
