@echo off
setlocal
pushd "%~dp0.."
if errorlevel 1 exit /b 1
git config core.hooksPath .githooks
if errorlevel 1 (
    popd
    exit /b 1
)
echo Activated Git hooks from .githooks
popd
