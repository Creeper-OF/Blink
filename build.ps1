param(
    [ValidateSet("Release", "Debug")]
    [string]$Configuration = "Release",
    [switch]$Clean,
    [switch]$Package,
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

# Do not override VSLANG=1033 on Chinese-only MSVC installs: CMake must detect the
# real localized /showIncludes prefix ("注意: 包含文件:") so Ninja tracks header deps.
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

if ($Package) {
    $DistDir = Join-Path $Root ".build\v2\dist"
    $StageDir = Join-Path $DistDir "Blink-v2.0.0-win64"
    $ZipPath = Join-Path $DistDir "Blink-v2.0.0-win64-portable.zip"
    if (Test-Path $StageDir) { Remove-Item -Recurse -Force $StageDir }
    if (Test-Path $ZipPath) { Remove-Item -Force $ZipPath }
    New-Item -ItemType Directory -Force -Path $StageDir | Out-Null
    foreach ($Name in $Exes) {
        $P = Join-Path $BinDir $Name
        if (Test-Path $P) { Copy-Item $P $StageDir }
    }
    Copy-Item (Join-Path $Root "README.md") $StageDir
    Copy-Item (Join-Path $Root "LICENSE") $StageDir
    Compress-Archive -Path (Join-Path $StageDir "*") -DestinationPath $ZipPath -CompressionLevel Optimal
    $ZipKb = [Math]::Round((Get-Item $ZipPath).Length / 1024.0, 1)
    Write-Host "[Blink v2] 便携包已生成：$ZipPath ($ZipKb KB)" -ForegroundColor Yellow
}

$ExePath = Join-Path $BinDir "Blink.exe"
if ($Run -and (Test-Path $ExePath)) {
    Start-Process -FilePath $ExePath
}
