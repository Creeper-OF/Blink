param(
    [ValidateSet("Release", "Debug")]
    [string]$Configuration = "Release",
    [switch]$Clean,
    [switch]$Run
)

$ErrorActionPreference = "Stop"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8

$Root = $PSScriptRoot
$BuildDir = Join-Path $Root ".build\v2\$Configuration"
$VcVars = "D:\DEV\C++\BuildTools2022\VC\Auxiliary\Build\vcvars64.bat"
$CmakeBin = "D:\DEV\C++\BuildTools2022\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin"
$NinjaBin = "D:\DEV\C++\BuildTools2022\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja"

if (-not (Test-Path $VcVars)) {
    throw "未找到 MSVC 编译环境：$VcVars"
}

if ($Clean -and (Test-Path $BuildDir)) {
    Remove-Item -Recurse -Force $BuildDir
}

$env:VSLANG = "1033"
$env:PATH = "$CmakeBin;$NinjaBin;$env:PATH"
$EnvCmd = "call `"$VcVars`" && cmake -S `"$Root`" -B `"$BuildDir`" -G Ninja -DCMAKE_BUILD_TYPE=$Configuration && cmake --build `"$BuildDir`" --parallel"

Write-Host "[Blink v2] 正在编译 ($Configuration / x64 / Ninja)..." -ForegroundColor Cyan
cmd.exe /c $EnvCmd
if ($LASTEXITCODE -ne 0) {
    throw "编译失败，退出码：$LASTEXITCODE"
}

$ExePath = Join-Path $BuildDir "bin\Blink.exe"
if (-not (Test-Path $ExePath)) {
    throw "未找到编译产物：$ExePath"
}

$SizeBytes = (Get-Item $ExePath).Length
$SizeKb = [Math]::Round($SizeBytes / 1024.0, 1)
$SizeMb = [Math]::Round($SizeBytes / 1MB, 3)
Write-Host "[Blink v2] 编译成功：$ExePath" -ForegroundColor Green
Write-Host "[Blink v2] 单文件体积：$SizeKb KB ($SizeMb MB)" -ForegroundColor Green

if ($Run) {
    Start-Process -FilePath $ExePath
}
