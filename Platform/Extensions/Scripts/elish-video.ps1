<#
.SYNOPSIS
    小米平板 5 Pro (elish) — 视频硬件解码 / 帧率诊断与开关脚本。

.DESCRIPTION
    这个脚本集中处理 Windows on ARM64 + 自研 Adreno 650 驱动下的「视频硬解」问题：

    * Edge / Chromium 122 默认走 Media Foundation (MF) 硬件解码器。ARM64 Windows 上
      没有 Qualcomm 的 MF MFT，MF 枚举不到任何硬件解码器，于是回退到 FFmpeg 软解，
      CPU 被打满（整机卡顿、Edge 视频只有 24 fps）。禁用 MediaFoundationClearPlayback
      策略后 Edge 改走 D3D11VA 路径，我们自研 UMD 里的 ID3D11VideoDecoder 才会被用上。
    * PotPlayer 之类没有注册 MF 的播放器，只能走 DXVA / D3D11VA；
      我们的 Venus 内核驱动 + DXVK 的 D3D11VA 解码器都已实现，低分辨率会话已能真实出帧。
    * 注意：**注册表只能切换「解码器」**，不能解决「呈现路径」。
      当前桌面是横屏 2560x1600，而面板（FB）是竖屏 1600x2560，
      DWM 每帧都要把交换链做一次 90° 转置拷贝进 FB —— 这才是刷新率上不去的根因。
      详见 Platform/Drivers/README.md。

.PARAMETER Action
    status   采集当前硬解状态与驱动性能（默认）
    enable   打开 Edge 的 D3D11VA 硬解策略（写 HKCU 策略）
    disable  回滚 Edge 的策略
    verify   只做验证（读取策略 / 驱动日志 / 进程 CPU）

.EXAMPLE
    .\elish-video.ps1 -Action status
    .\elish-video.ps1 -Action enable
    .\elish-video.ps1 -Action disable
#>
[CmdletBinding()]
param(
    [ValidateSet('status', 'enable', 'disable', 'verify')]
    [string]$Action = 'status'
)

$ErrorActionPreference = 'Continue'

# ---------------------------------------------------------------- Edge 策略 --
# MediaFoundationClearPlayback 是 Chromium 的一个 feature：打开时 Chromium 允许
# Media Foundation 走 "clear playback"（免 DRM 的硬件解码路径）。在 ARM64 Windows 上
# MF 枚举不到任何硬件 MFT，Chromium 就会一直尝试 MF 并最终回退软解。
# 关掉它之后 Chromium 改用 D3D11VA（gpu::gles2::GLES2DecoderImpl 的 D3D11 路径），
# 我们的 UMD 里 a650_d11_video.cpp 实现了 ID3D11VideoDecoder，于是硬解生效。
$EdgePolicyKey = 'HKCU:\Software\Policies\Microsoft\Edge'
$EdgePolicyName = 'DisabledFeatures'
$EdgePolicyValue = 'MediaFoundationClearPlayback'

# 额外的 Chromium 开关（放到 Edge 的命令行里更稳，这里只给提示）
$EdgeExtraSwitches = @(
    '--disable-features=MediaFoundationClearPlayback'
)

function Write-Head($text) {
    Write-Host ''
    Write-Host "=== $text ===" -ForegroundColor Cyan
}

function Get-EdgePolicyState {
    $state = [ordered]@{
        Path      = $EdgePolicyKey
        Name      = $EdgePolicyName
        Exists    = $false
        Value     = $null
        Features  = @()
    }
    if (Test-Path $EdgePolicyKey) {
        $item = Get-ItemProperty -Path $EdgePolicyKey -Name $EdgePolicyName -ErrorAction SilentlyContinue
        if ($item) {
            $state.Exists = $true
            $state.Value  = [string]$item.$EdgePolicyName
            $state.Features = $state.Value -split ';' | Where-Object { $_ -ne '' }
        }
    }
    return $state
}

function Set-EdgePolicy {
    param([bool]$On)
    if (-not (Test-Path $EdgePolicyKey)) {
        New-Item -Path $EdgePolicyKey -Force | Out-Null
    }
    $cur = Get-EdgePolicyState
    $list = [System.Collections.Generic.List[string]]::new()
    foreach ($f in $cur.Features) { if ($f -ne $EdgePolicyValue) { $list.Add($f) } }
    if ($On) { $list.Insert(0, $EdgePolicyValue) }
    if ($list.Count -eq 0) {
        Remove-ItemProperty -Path $EdgePolicyKey -Name $EdgePolicyName -ErrorAction SilentlyContinue
    } else {
        New-ItemProperty -Path $EdgePolicyKey -Name $EdgePolicyName -Value ($list -join ';') `
            -PropertyType String -Force | Out-Null
    }
    return (Get-EdgePolicyState)
}

function Get-VenusState {
    $log = 'C:\Windows\Temp\elish-venus.log'
    if (-not (Test-Path $log)) {
        # 退回到驱动包目录里可能存在的其它名字
        $alt = Get-ChildItem C:\Windows\Temp -Filter 'elish-venus*.log' -ErrorAction SilentlyContinue |
               Select-Object -First 1
        if ($alt) { $log = $alt.FullName }
    }
    $res = [ordered]@{ Log = $log; Exists = $false; Sessions = 0; Frames = 0; LastLine = '' }
    if (Test-Path $log) {
        $res.Exists = $true
        $txt = Get-Content $log -Raw -ErrorAction SilentlyContinue
        if ($txt) {
            $res.Sessions = ([regex]::Matches($txt, 'OPEN_SESSION OK')).Count
            # 每个 FBD#... err=0 表示一帧成功解码并回填
            $res.Frames   = ([regex]::Matches($txt, 'FBD#[0-9A-Fa-f]+ err=0')).Count
            $lines = $txt -split "`r?`n" | Where-Object { $_ -ne '' }
            if ($lines.Count) { $res.LastLine = $lines[-1] }
        }
    }
    return $res
}

function Get-GpuPerf {
    $log = 'C:\Windows\elish-gpu-kmd.log'
    $res = [ordered]@{ Exists = $false; Raw = @() }
    if (Test-Path $log) {
        $res.Exists = $true
        $res.Raw = Get-Content $log -Tail 4000 -ErrorAction SilentlyContinue |
                   Where-Object { $_ -match 'perf:|disp: copies|copy fails|diag front|fbmap:' }
    }
    return $res
}

function Show-Status {
    Write-Head 'Edge 硬解策略'
    $st = Get-EdgePolicyState
    if ($st.Exists) {
        Write-Host ("  策略值      : " + $st.Value)
        if ($st.Features -contains $EdgePolicyValue) {
            Write-Host '  状态        : 已禁用 MediaFoundationClearPlayback -> Edge 走 D3D11VA 硬解' -ForegroundColor Green
        } else {
            Write-Host '  状态        : 未禁用 MediaFoundationClearPlayback -> Edge 会尝试 MF 并可能回退软解' -ForegroundColor Yellow
        }
    } else {
        Write-Host '  策略        : 未设置（Edge 会走 MF，ARM64 上无硬件 MFT -> 软解）' -ForegroundColor Yellow
    }

    Write-Head 'Venus 硬解会话（内核驱动日志）'
    $v = Get-VenusState
    if (-not $v.Exists) {
        Write-Host '  未找到 C:\Windows\Temp\elish-venus.log（服务未运行或未产生日志）' -ForegroundColor Yellow
    } else {
        Write-Host ("  日志        : " + $v.Log)
        Write-Host ("  打开会话数  : " + $v.Sessions)
        Write-Host ("  成功回填帧  : " + $v.Frames)
        if ($v.LastLine) { Write-Host ("  最后一行    : " + $v.LastLine) }
    }

    Write-Head '相关进程 CPU（%ProcessorTime 为 100 = 1 核）'
    Get-Process -Name msedge, msedgewebview2, PotPlayerMini64, PotPlayerMini, dwm -ErrorAction SilentlyContinue |
        Select-Object Id, ProcessName, @{N='CPU%';E={[math]::Round($_.CPU,1)}}, @{N='WS(MB)';E={[math]::Round($_.WorkingSet64/1MB,0)}} |
        Format-Table -AutoSize | Out-String | Write-Host

    Write-Head '驱动性能窗口（最近若干条）'
    $p = Get-GpuPerf
    if (-not $p.Exists) {
        Write-Host '  未找到 C:\Windows\elish-gpu-kmd.log' -ForegroundColor Yellow
    } else {
        $p.Raw | Select-Object -Last 24 | ForEach-Object { Write-Host ("  " + $_.Trim()) }
    }

    Write-Head '结论提示'
    Write-Host '  * 注册表只决定「用哪个解码器」，解决不了「刷新率上不去」。'
    Write-Host '  * 现在的瓶颈是呈现路径：桌面横屏 2560x1600 -> 面板竖屏 1600x2560，'
    Write-Host '    DWM 每帧要转置整屏（16.38 MB 读 + 16.38 MB 写）才能进 FB。'
    Write-Host '  * 零拷贝方案见 docs/elish-zero-copy-plan.md。'
}

switch ($Action) {
    'enable' {
        $r = Set-EdgePolicy -On $true
        Write-Host ("已写入策略: " + $EdgePolicyKey + '\' + $EdgePolicyName + ' = ' + $r.Value) -ForegroundColor Green
        Write-Host '请**注销或重启 Edge** 后生效（策略在进程启动时读取）。' -ForegroundColor Yellow
        Write-Host ('可选：给 Edge 快捷方式追加 ' + ($EdgeExtraSwitches -join ' '))
    }
    'disable' {
        $r = Set-EdgePolicy -On $false
        Write-Host ("已回滚策略: " + $EdgePolicyKey + '\' + $EdgePolicyName + ' = ' + $(if ($r.Exists) { $r.Value } else { '(已删除)' })) -ForegroundColor Green
        Write-Host '请重启 Edge 使其重新读取策略。' -ForegroundColor Yellow
    }
    'verify' { Show-Status }
    default  { Show-Status }
}
