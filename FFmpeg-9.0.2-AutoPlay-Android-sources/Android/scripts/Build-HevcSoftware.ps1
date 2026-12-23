#requires -Version 7.0
param(
    [Parameter(Mandatory)][ValidateSet('ExtractCodec','ExtractRest','PrepareLinuxTools','RamBuild','Configure','Avutil','Swresample','Avcodec','Swscale','Avformat','Bridge','Verify')][string]$Step,
    [ValidateSet('x64','arm64')][string]$Abi = 'x64',
    [switch]$UseWsl
)
$ErrorActionPreference = 'Stop'
$root = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '../..'))
$work = Join-Path $root 'artifacts/android/hevc-native'
$source = Join-Path $work 'ffmpeg-9.0.2'
$stage = Join-Path $work $Abi
$build = Join-Path $stage 'build'
$ndk = Join-Path $root 'artifacts/android/toolchain/android-ndk-r30/toolchains/llvm/prebuilt/windows-x86_64/bin'
$msys = Join-Path $root 'artifacts/dev-tools/msys64'
$bash = Join-Path $msys 'usr/bin/bash.exe'
$target = if ($Abi -eq 'arm64') { 'aarch64-linux-android26' } else { 'x86_64-linux-android26' }
$archive = Join-Path $root 'artifacts/cache/ffmpeg-9.0.2.tar.xz'
$sourceSha = '8C3850283EB25FA026482078A04051E0BE17347B09EF81A0849BEC15A96E002E'

New-Item -ItemType Directory -Force $work,$stage,(Join-Path $stage 'tmp') | Out-Null
$env:TEMP = Join-Path $stage 'tmp'
$env:TMP = $env:TEMP

function Invoke-Stage([string]$Executable, [string[]]$Arguments, [int]$MaxSeconds = 115) {
    $start = [Diagnostics.ProcessStartInfo]::new($Executable)
    $start.UseShellExecute = $false
    $start.WorkingDirectory = $root
    $start.RedirectStandardOutput = $start.RedirectStandardError = $true
    foreach ($argument in $Arguments) { $start.ArgumentList.Add($argument) }
    $process = [Diagnostics.Process]::Start($start)
    try {
        $stdout = $process.StandardOutput.ReadToEndAsync()
        $stderr = $process.StandardError.ReadToEndAsync()
        $done = $process.WaitForExit($MaxSeconds * 1000)
        if (!$done) {
            try { $process.Kill($true) } catch [InvalidOperationException] { Write-Warning $_ }
            throw "Android HEVC $Step 达到 $MaxSeconds 秒有界期限。"
        }
        $log = Join-Path $stage "$Step.log"
        [IO.File]::WriteAllText($log, $stdout.GetAwaiter().GetResult() + $stderr.GetAwaiter().GetResult())
        Get-Content -LiteralPath $log -Tail 12
        if (!$done -or $process.ExitCode -ne 0) { throw "Android HEVC $Step 失败或超时。$log" }
    }
    finally { $process.Dispose() }
}

function Convert-ToMsysPath([string]$Path) {
    $full = [IO.Path]::GetFullPath($Path)
    if ($full -notmatch '^([A-Za-z]):([\\/].*)$') { throw "MSYS 请使用工程映射盘路径。$full" }
    return '/' + $Matches[1].ToLowerInvariant() + $Matches[2].Replace('\','/')
}

function Get-WslRepositoryArguments {
    $windowsRoot = [IO.Path]::GetPathRoot($root)
    $mountSource = $windowsRoot.TrimEnd('\')
    if ($mountSource -match '^[A-Za-z]:$') {
        $drive = Get-PSDrive -Name $mountSource.Substring(0,1)
        if ($drive.DisplayRoot) { $mountSource = $drive.DisplayRoot }
    }
    return @($mountSource,[IO.Path]::GetRelativePath($windowsRoot,$root).Replace('\','/'))
}

if ($Step -eq 'RamBuild') {
    $command = 'set -eu; mkdir -p /mnt/autosd; mountpoint -q /mnt/autosd || mount -t drvfs "$1" /mnt/autosd; repo="/mnt/autosd/$2"; exec timeout -k 2s 1180s bash "$repo/Android/native/hevc/build-ram.sh" "$repo"'
    # 外层为全组预算。每个配置、编译、链接阶段由 build-ram.sh 单独限时。
    Invoke-Stage (Get-Command wsl.exe).Source (@('-d','Ubuntu-24.04','--cd','/','-u','root','--exec','bash','-c',$command,'_') + (Get-WslRepositoryArguments)) 1190
} elseif ($Step -eq 'PrepareLinuxTools') {
    $command = 'set -eu; mkdir -p /mnt/autosd; mountpoint -q /mnt/autosd || mount -t drvfs "$1" /mnt/autosd; repo="/mnt/autosd/$2"; exec timeout -k 2s 108s bash "$repo/Android/native/hevc/extract-linux-tools.sh" "$repo/artifacts/android/hevc-native/llvm-linux"'
    Invoke-Stage (Get-Command wsl.exe).Source (@('-d','Ubuntu-24.04','--cd','/','-u','root','--exec','bash','-c',$command,'_') + (Get-WslRepositoryArguments))
} elseif ($UseWsl -and $Step -in @('Configure','Avutil','Swresample','Avcodec','Swscale','Avformat','Bridge')) {
    $command = 'set -eu; mkdir -p /mnt/autosd; mountpoint -q /mnt/autosd || mount -t drvfs "$1" /mnt/autosd; repo="/mnt/autosd/$2"; test -f "$repo/Android/native/hevc/build-ffmpeg-linux.sh"; exec timeout -k 2s 108s bash "$repo/Android/native/hevc/build-ffmpeg-linux.sh" "$repo" "$3" "$4"'
    Invoke-Stage (Get-Command wsl.exe).Source (@('-d','Ubuntu-24.04','--cd','/','-u','root','--exec','bash','-c',$command,'_') + (Get-WslRepositoryArguments) + @($Abi,$Step))
} elseif ($Step -in @('ExtractCodec','ExtractRest')) {
    if ((Get-FileHash -LiteralPath $archive).Hash -cne $sourceSha) { throw 'FFmpeg 9.0.2 缓存源码校验未通过。' }
    $part = if ($Step -eq 'ExtractCodec') { 'codec' } else { 'rest' }
    Invoke-Stage (Get-Command python).Source @((Join-Path $root 'Android/native/hevc/extract-source.py'),$archive,$work,$part)
} elseif ($Step -in @('Configure','Avutil','Swresample','Avcodec','Swscale','Avformat')) {
    if (!(Test-Path -LiteralPath (Join-Path $work 'source-codec.ready')) -or
        !(Test-Path -LiteralPath (Join-Path $work 'source-rest.ready'))) { throw '请先运行 ExtractCodec 和 ExtractRest 阶段。' }
    Invoke-Stage $bash @('--noprofile','--norc',(Convert-ToMsysPath (Join-Path $root 'Android/native/hevc/build-ffmpeg.sh')),
        (Convert-ToMsysPath $msys),(Convert-ToMsysPath $ndk),(Convert-ToMsysPath $work),$Abi,$Step)
} elseif ($Step -eq 'Bridge') {
    $code = Join-Path $root 'Android/native/hevc/autoplay_hevc.c'
    $mediaBridge = Join-Path $root 'Android/native/hevc/autoplay_media_bridge.c'
    $aaudio = Join-Path $root 'Android/native/hevc/autoplay_aaudio.c'
    $usbUac = Join-Path $root 'Android/native/hevc/autoplay_usb_uac.c'
    foreach ($lib in @('avcodec','avutil','swscale','swresample','avformat')) {
        $fromBuild = Join-Path $build "lib$lib/lib$lib.so"
        $destLib = Join-Path $stage "lib$lib.so"
        if (Test-Path -LiteralPath $fromBuild) {
            Copy-Item -LiteralPath $fromBuild -Destination $destLib -Force
        } elseif (!(Test-Path -LiteralPath $destLib)) {
            throw "缺少预构建共享库：$destLib"
        }
    }
    Invoke-Stage (Join-Path $ndk 'clang.exe') @("--target=$target",'-std=c17','-O3','-shared','-fPIC','-Wall','-Wextra','-Werror',
        '-fvisibility=hidden','-Wl,--no-undefined','-Wl,-z,max-page-size=16384,-z,common-page-size=16384','-Wl,-soname,libautoplay_hevc.so',
        '-I',$stage,'-I',$build,'-I',$source,$code,$mediaBridge,$aaudio,$usbUac,'-L',$stage,'-lavformat','-lavcodec','-lavutil','-lswscale','-lswresample','-landroid','-lnativewindow','-ldl','-lm','-o',(Join-Path $stage 'libautoplay_hevc.so'))
} else {
    $readelf = Join-Path $ndk 'llvm-readelf.exe'
    foreach ($lib in @('autoplay_hevc','avcodec','avutil','swscale','swresample','avformat')) {
        $elf = Join-Path $stage "lib$lib.so"
        $data = & $readelf -h -l -d -n $elf
        if ($LASTEXITCODE) { throw "无法读取 ELF。$elf" }
        $loads = @($data | Where-Object { $_ -match '^\s+LOAD\s' })
        if ($loads.Count -eq 0 -or @($loads | Where-Object { $_ -notmatch '\b0x4000\s*$' }).Count) {
            throw "ELF 可加载段未全部对齐到 16 KiB。$elf"
        }
        $machine = if ($Abi -eq 'arm64') { 'AArch64' } else { 'Advanced Micro Devices X86-64' }
        if (-not ($data -match ('Machine:\s+' + $machine))) { throw "ELF ABI 无法匹配。$elf" }
        if (-not ($data -match ('\(SONAME\).*\[lib' + $lib + '\.so\]'))) { throw "ELF SONAME 无法匹配。$elf" }
        if (-not ($data -match 'description data: 1a 00 00 00 72 33 30 00')) { throw "ELF Android API 26 / NDK r30 标记缺失。$elf" }
        $system = @('libandroid.so','libnativewindow.so','libc.so','libdl.so','libm.so','libz.so')
        $local = @('libavcodec.so','libavutil.so','libswscale.so','libswresample.so','libavformat.so')
        foreach ($row in ($data -match '\(NEEDED\)')) {
            if ($row -notmatch '\[([^\]]+)\]' -or $Matches[1] -notin ($system + $local)) {
                throw "ELF 依赖闭包包含未获验证的库。$row"
            }
            if ($Matches[1] -in $local -and !(Test-Path -LiteralPath (Join-Path $stage $Matches[1]))) {
                throw "ELF 同 ABI 缺少动态依赖。$row"
            }
        }
        $data | Set-Content -LiteralPath (Join-Path $stage "$lib.elf.txt") -Encoding utf8NoBOM
        Get-FileHash -LiteralPath $elf
    }
}
