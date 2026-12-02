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

$BinDir = Join-Path $BuildDir "bin"
$Exes = @("Blink.exe", "BlinkIndexService.exe", "blinkctl.exe", "BlinkShellHost.exe")
$TotalBytes = 0
foreach ($Name in $Exes) {
    $P = Join-Path $BinDir $Name
    if (Test-Path $P) {
        $Sz = (Get-Item $P).Length
        $TotalBytes += $Sz
        $Kb = [Math]::Round($Sz / 1024.0, 1)
        Write-Host ("[Blink v2] {0,-22} {1,7} KB" -f $Name, $Kb) -ForegroundColor Green
    }
}
$TotalMb = [Math]::Round($TotalBytes / 1MB, 3)
Write-Host "[Blink v2] 全套总体积：$TotalMb MB ($BinDir)" -ForegroundColor Cyan

$ExePath = Join-Path $BinDir "Blink.exe"
if ($Run -and (Test-Path $ExePath)) {
    Start-Process -FilePath $ExePath
}
