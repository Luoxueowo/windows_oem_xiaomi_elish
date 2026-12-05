<#
.SYNOPSIS
  elish-brightness.ps1 -- 小米平板 5 Pro (elish) KTZ8866 屏幕背光动态控制脚本 (\\.\ElishBacklight)

.EXAMPLES
  .\elish-brightness.ps1                  # 查看当前亮度与 KTZ8866 寄存器状态
  .\elish-brightness.ps1 -Percent 60      # 设置 60% 亮度
  .\elish-brightness.ps1 -Level 1200 -Save # 设置原始亮度值 (0..2047) 并保存为开机默认
  .\elish-brightness.ps1 -Up / -Down      # 亮度 +10% / -10%
  .\elish-brightness.ps1 -Off / -On       # 关闭 / 开启背光 (BL_EN)
  .\elish-brightness.ps1 -Tray            # 启动托盘亮度滑块图标
#>
[CmdletBinding(DefaultParameterSetName = 'Info')]
param(
    [Parameter(ParameterSetName = 'Level')]   [ValidateRange(0, 2047)] [int]$Level = -1,
    [Parameter(ParameterSetName = 'Percent')] [ValidateRange(0, 100)]  [int]$Percent = -1,
    [Parameter(ParameterSetName = 'Up')]      [switch]$Up,
    [Parameter(ParameterSetName = 'Down')]    [switch]$Down,
    [Parameter(ParameterSetName = 'Off')]     [switch]$Off,
    [Parameter(ParameterSetName = 'On')]      [switch]$On,
    [Parameter(ParameterSetName = 'Reg')]     [string]$Reg,
    [Parameter(ParameterSetName = 'Tray')]    [switch]$Tray,
    [switch]$Save,
    [switch]$Force
)
$ErrorActionPreference = 'Stop'

$IOCTL_GET_INFO  = [uint32]'0x8A112400'
$IOCTL_SET_LEVEL = [uint32]'0x8A112404'
$IOCTL_READ_REG  = [uint32]'0x8A112408'
$IOCTL_SET_POWER = [uint32]'0x8A11240C'
$SETF_PERSIST = 1; $SETF_BELOWMIN = 2
$INFO_SIZE = 60

if (-not ('ElishBl' -as [type])) {
Add-Type -Language CSharp -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

public static class ElishBl {
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern SafeFileHandle CreateFileW(string name, uint access, uint share, IntPtr sa, uint disp, uint flags, IntPtr tmpl);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool DeviceIoControl(SafeFileHandle h, uint code, byte[] inBuf, int inLen, byte[] outBuf, int outLen, out int ret, IntPtr ov);

    public static byte[] Ioctl(uint code, byte[] inBuf, int outLen) {
        SafeFileHandle h = CreateFileW("\\\\.\\ElishBacklight", 0xC0000000u, 3u, IntPtr.Zero, 3u, 0u, IntPtr.Zero);
        if (h.IsInvalid) throw new Win32Exception(Marshal.GetLastWin32Error(), "open \\\\.\\ElishBacklight");
        using (h) {
            byte[] o = new byte[outLen];
            int r = 0;
            if (!DeviceIoControl(h, code, inBuf, inBuf == null ? 0 : inBuf.Length, outLen == 0 ? null : o, outLen, out r, IntPtr.Zero))
                throw new Win32Exception(Marshal.GetLastWin32Error(), string.Format("IOCTL 0x{0:X8}", code));
            Array.Resize(ref o, r);
            return o;
        }
    }
}
'@
}

function Get-BlInfo {
    $b = [ElishBl]::Ioctl($IOCTL_GET_INFO, $null, $INFO_SIZE)
    if ($b.Length -lt $INFO_SIZE) { throw "short GET_INFO ($($b.Length) B)" }
    $u = { param($i) [BitConverter]::ToUInt32($b, 4 * $i) }
    [pscustomobject]@{
        Version = & $u 0; State = & $u 1; Level = & $u 2; MaxLevel = & $u 3; MinLevel = & $u 4
        LastError = & $u 5; Xfers = & $u 6; Errors = & $u 7; Regs = $b[36..59]
    }
}

function Pct2Code([int]$p, $i) { [int][math]::Round($i.MinLevel + ($i.MaxLevel - $i.MinLevel) * $p / 100.0) }
function Code2Pct([int]$c, $i) { if ($c -le $i.MinLevel) { 0 } else { [int][math]::Round(100.0 * ($c - $i.MinLevel) / ($i.MaxLevel - $i.MinLevel)) } }

function Set-BlLevel([int]$code, [switch]$persist, [switch]$force) {
    $f = 0; if ($persist) { $f = $f -bor $SETF_PERSIST }; if ($force) { $f = $f -bor $SETF_BELOWMIN }
    $in = [byte[]]::new(8)
    [BitConverter]::GetBytes([uint32]$code).CopyTo($in, 0)
    [BitConverter]::GetBytes([uint32]$f).CopyTo($in, 4)
    [void][ElishBl]::Ioctl($IOCTL_SET_LEVEL, $in, 0)
}

function Show-BlInfo($i) {
    Write-Output ("elishbl v{0}  state=0x{1:X}  level={2}/{3} (~{4}%, min {5})  xfers={6} errors={7}" -f `
        $i.Version, $i.State, $i.Level, $i.MaxLevel, (Code2Pct $i.Level $i), $i.MinLevel, $i.Xfers, $i.Errors)
}

function Start-Tray {
    Add-Type -AssemblyName System.Windows.Forms, System.Drawing
    $i = Get-BlInfo
    $ni = New-Object System.Windows.Forms.NotifyIcon
    $ni.Icon = [System.Drawing.SystemIcons]::Information
    $ni.Text = "elish: $(Code2Pct $i.Level $i)%"
    $ni.Visible = $true
    $form = New-Object System.Windows.Forms.Form
    $form.FormBorderStyle = 'FixedToolWindow'; $form.StartPosition = 'Manual'; $form.TopMost = $true
    $form.Size = New-Object System.Drawing.Size(420, 110); $form.Text = 'elish Brightness'; $form.ShowInTaskbar = $false
    $tb = New-Object System.Windows.Forms.TrackBar
    $tb.Minimum = 0; $tb.Maximum = 100; $tb.TickFrequency = 10; $tb.Dock = 'Fill'; $tb.Value = (Code2Pct $i.Level $i)
    $form.Controls.Add($tb)
    $tb.add_ValueChanged({
        try { Set-BlLevel (Pct2Code $tb.Value $i); $ni.Text = "elish: $($tb.Value)%" } catch { $ni.Text = "elish: error" }
    })
    $form.add_Deactivate({ $form.Hide() })
    $form.add_FormClosing({ param($s, $e) if ($e.CloseReason -eq 'UserClosing') { $e.Cancel = $true; $form.Hide() } })
    $ni.add_MouseClick({ param($s, $e)
        if ($e.Button -eq 'Left') {
            $wa = [System.Windows.Forms.Screen]::PrimaryScreen.WorkingArea
            $form.Location = New-Object System.Drawing.Point(($wa.Right - $form.Width - 8), ($wa.Bottom - $form.Height - 8))
            $form.Show(); $form.Activate()
        } })
    $menu = New-Object System.Windows.Forms.ContextMenuStrip
    foreach ($p in 10, 25, 40, 55, 70, 85, 100) {
        $it = $menu.Items.Add("$p %"); $it.Tag = $p
        $it.add_Click({ param($s, $e) Set-BlLevel (Pct2Code $s.Tag $i); $tb.Value = $s.Tag })
    }
    [void]$menu.Items.Add('-')
    $sv = $menu.Items.Add('Save as startup level'); $sv.add_Click({ Set-BlLevel (Pct2Code $tb.Value $i) -persist })
    $ex = $menu.Items.Add('Exit'); $ex.add_Click({ $ni.Visible = $false; [System.Windows.Forms.Application]::Exit() })
    $ni.ContextMenuStrip = $menu
    [System.Windows.Forms.Application]::Run()
}

switch ($PSCmdlet.ParameterSetName) {
    'Info'    { Show-BlInfo (Get-BlInfo) }
    'Level'   { Set-BlLevel $Level -persist:$Save -force:$Force; Show-BlInfo (Get-BlInfo) }
    'Percent' { $i = Get-BlInfo; Set-BlLevel (Pct2Code $Percent $i) -persist:$Save -force:$Force; Show-BlInfo (Get-BlInfo) }
    'Up'      { $i = Get-BlInfo; $p = [math]::Min(100, (Code2Pct $i.Level $i) + 10); Set-BlLevel (Pct2Code $p $i) -persist:$Save; Show-BlInfo (Get-BlInfo) }
    'Down'    { $i = Get-BlInfo; $p = [math]::Max(0, (Code2Pct $i.Level $i) - 10); Set-BlLevel (Pct2Code $p $i) -persist:$Save; Show-BlInfo (Get-BlInfo) }
    'Off'     { [void][ElishBl]::Ioctl($IOCTL_SET_POWER, [BitConverter]::GetBytes([uint32]0), 0); Write-Output 'BL_EN=0' }
    'On'      { [void][ElishBl]::Ioctl($IOCTL_SET_POWER, [BitConverter]::GetBytes([uint32]1), 0); Write-Output 'BL_EN=1' }
    'Reg'     { $n = [uint32]$Reg; $o = [ElishBl]::Ioctl($IOCTL_READ_REG, [BitConverter]::GetBytes($n), 4)
                Write-Output ("reg 0x{0:X2} = 0x{1:X2}" -f $n, [BitConverter]::ToUInt32($o, 0)) }
    'Tray'    { Start-Tray }
}
