@echo off
rem 交叉编译 Go agent 内核到 app 的 jniLibs。
rem 需要 Go 1.23+：设 BOCODE_GO 指向 go.exe，或 go 已在 PATH。
setlocal
cd /d "%~dp0"

set "GO_BIN=%BOCODE_GO%"
if "%GO_BIN%"=="" set "GO_BIN=go"
where %GO_BIN% >nul 2>nul || (echo 找不到 go（可设 BOCODE_GO 环境变量） & exit /b 1)

set CGO_ENABLED=0
set GOOS=android
set GOARCH=arm64
%GO_BIN% build -trimpath -ldflags="-s -w" -o ..\app\src\main\jniLibs\arm64-v8a\libagentcore.so .
if errorlevel 1 exit /b 1

rem android/amd64 需要 cgo 外链；模拟器 ABI 用静态 linux/amd64 代替
set GOOS=linux
set GOARCH=amd64
%GO_BIN% build -trimpath -ldflags="-s -w" -o ..\app\src\main\jniLibs\x86_64\libagentcore.so .
if errorlevel 1 exit /b 1

dir ..\app\src\main\jniLibs\arm64-v8a\libagentcore.so ..\app\src\main\jniLibs\x86_64\libagentcore.so
