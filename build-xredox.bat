@echo off
setlocal

set "D=%~dp0"
set "DotNet=%D%Engine\Binaries\ThirdParty\DotNet\10.0\win-x64\dotnet.exe"
if not exist "%DotNet%" (
	echo ERROR: Bundled .NET SDK is missing: "%DotNet%"
	exit /b 1
)

set "Receiver=%D%Engine\Source\Programs\XREDox\tools\REDox.Unreal\REDox.Unreal.csproj"
if not exist "%Receiver%" (
	echo ERROR: X:RE:Dox submodule is missing. Run: git submodule update --init Engine/Source/Programs/XREDox
	exit /b 1
)

"%DotNet%" build "%Receiver%" -c Release -o "%D%Engine\Binaries\DotNET\XREDox" --nologo
exit /b %errorlevel%
