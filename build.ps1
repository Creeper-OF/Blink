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

# Defense-in-depth: on Chinese Windows (CP936), Ninja's /showIncludes prefix can fail to match
# UTF-8 paths/headers and leave stale .obj files with shifted enum/struct offsets!
# Automatically force a clean rebuild whenever any .h/.hpp under src/ is newer than the oldest .obj.
if (-not $Clean -and (Test-Path $BuildDir)) {
    $NewestHeader = Get-ChildItem -Path (Join-Path $Root "src") -Recurse -Include *.h,*.hpp -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 1
    $OldestObj = Get-ChildItem -Path $BuildDir -Recurse -Filter *.obj -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTimeUtc | Select-Object -First 1
    if ($NewestHeader -and $OldestObj -and ($NewestHeader.LastWriteTimeUtc -gt $OldestObj.LastWriteTimeUtc)) {
        Write-Host "[Blink v2] 检测到头文件变更 ($($NewestHeader.Name))，自动触发全量安全重编以防 ABI 错位..." -ForegroundColor Yellow
        Remove-Item -Recurse -Force $BuildDir
    }
}

# Run inside UTF-8 codepage (65001) via a temporary pure-ASCII subst drive when the project root
# contains non-ASCII characters (works around CMake 3.31-msvc6 0xC0000409 on CJK paths).
$env:PATH = "$CmakeBin;$NinjaBin;$env:PATH"
$RelBuildDir = ".build/v2/$Configuration"
$UseSubst = ($Root -match '[^\x00-\x7F]')
$SubstDrive = $null
if ($UseSubst) {
    foreach ($L in @('B','Y','Z','X','W','V')) {
        if (-not (Test-Path "${L}:\")) { $SubstDrive = "${L}:"; break }
    }
}

Write-Host "[Blink v2] 正在编译 ($Configuration / x64 / Ninja)..." -ForegroundColor Cyan
$BuildExit = 0
if ($SubstDrive) {
    subst $SubstDrive $Root
    Push-Location "$SubstDrive\"
    try {
        $EnvCmd = "call `"$VcVars`" >nul && chcp 65001 >nul && cmake -S $SubstDrive/ -B $SubstDrive/$RelBuildDir -G Ninja -DCMAKE_BUILD_TYPE=$Configuration && cmake --build $SubstDrive/$RelBuildDir --parallel"
        cmd.exe /c $EnvCmd
        $BuildExit = $LASTEXITCODE
    } finally {
        Pop-Location
        subst $SubstDrive /D 2>$null
    }
} else {
    Push-Location $Root
    try {
        $EnvCmd = "call `"$VcVars`" >nul && chcp 65001 >nul && cmake -S . -B `"$RelBuildDir`" -G Ninja -DCMAKE_BUILD_TYPE=$Configuration && cmake --build `"$RelBuildDir`" --parallel"
        cmd.exe /c $EnvCmd
        $BuildExit = $LASTEXITCODE
    } finally {
        Pop-Location
    }
}
if ($BuildExit -ne 0) {
    throw "编译失败，退出码：$BuildExit"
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
