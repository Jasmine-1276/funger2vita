@echo off
rem Builds build-tools\prepare-vita-assets.exe with the C# compiler that ships
rem with Windows (.NET Framework 4.x); no SDK or PowerShell is required.
setlocal
set "CSC=%WINDIR%\Microsoft.NET\Framework64\v4.0.30319\csc.exe"
if not exist "%CSC%" set "CSC=%WINDIR%\Microsoft.NET\Framework\v4.0.30319\csc.exe"
if not exist "%CSC%" (
  echo The .NET Framework 4 C# compiler was not found.
  exit /b 1
)
set "OUT=%~dp0..\build-tools"
if not exist "%OUT%" mkdir "%OUT%"
"%CSC%" /nologo /target:exe /optimize+ /platform:anycpu /out:"%OUT%\prepare-vita-assets.exe" ^
  /reference:System.Drawing.dll /reference:System.Web.Extensions.dll /reference:System.Core.dll ^
  "%~dp0PrepareVitaAssets.cs"
exit /b %errorlevel%
