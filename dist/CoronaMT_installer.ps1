param(
    [ValidateSet("Install", "Uninstall")]
    [string]$Action = "Install",
    [string]$TargetDir = "",
    [switch]$SilentTest
)

$ErrorActionPreference = "Stop"

Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
[System.Windows.Forms.Application]::EnableVisualStyles()

function Show-Msg {
    param([string]$Text, [string]$Title, [System.Windows.Forms.MessageBoxIcon]$Icon = [System.Windows.Forms.MessageBoxIcon]::Information)
    if ($SilentTest) {
        Write-Output "[$Title] $Text"
    } else {
        [System.Windows.Forms.MessageBox]::Show($Text, $Title, [System.Windows.Forms.MessageBoxButtons]::OK, $Icon) | Out-Null
    }
}

function Resolve-Ra3DataDir {
    param([string]$PickedPath)
    if ([string]::IsNullOrWhiteSpace($PickedPath)) { return $null }
    $clean = $PickedPath.TrimEnd('\', '/')
    if (Test-Path -LiteralPath (Join-Path $clean "ra3_1.12.game") -PathType Leaf) {
        return $clean
    }
    $subData = Join-Path $clean "Data"
    if (Test-Path -LiteralPath (Join-Path $subData "ra3_1.12.game") -PathType Leaf) {
        return $subData
    }
    return $null
}

function Get-DefaultInitialDir {
    $regPaths = @(
        "HKLM:\SOFTWARE\WOW6432Node\Electronic Arts\Electronic Arts\Red Alert 3",
        "HKLM:\SOFTWARE\Electronic Arts\Electronic Arts\Red Alert 3"
    )
    foreach ($rp in $regPaths) {
        try {
            $val = (Get-ItemProperty -Path $rp -Name "Install Dir" -ErrorAction SilentlyContinue)."Install Dir"
            if ($val -and (Test-Path -LiteralPath $val -PathType Container)) {
                return $val.TrimEnd('\')
            }
        } catch {}
    }
    return ""
}

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$requiredFiles = @("CoronaMT.dll", "winmm.dll", "CoronaMT.ini")

if ($Action -eq "Install") {
    $missing = @()
    foreach ($f in $requiredFiles) {
        if (-not (Test-Path -LiteralPath (Join-Path $scriptDir $f) -PathType Leaf)) {
            $missing += $f
        }
    }
    if ($missing.Count -gt 0) {
        Show-Msg ("安装目录缺少必要文件：" + ($missing -join ", ") + "`r`n`r`n请先将整个压缩包完整解压后再运行本安装脚本。") "CoronaMT 安装失败" ([System.Windows.Forms.MessageBoxIcon]::Error)
        exit 2
    }
}

if (Get-Process -Name "ra3_1.12" -ErrorAction SilentlyContinue) {
    Show-Msg "检测到《红色警戒 3》(ra3_1.12.game) 正在运行。`r`n请先完全关闭游戏，再重新运行本脚本。" "请先关闭游戏" ([System.Windows.Forms.MessageBoxIcon]::Warning)
    exit 3
}

$picked = $TargetDir
if ([string]::IsNullOrWhiteSpace($picked)) {
    $owner = New-Object System.Windows.Forms.Form
    $owner.TopMost = $true
    $owner.StartPosition = [System.Windows.Forms.FormStartPosition]::CenterScreen

    $dlg = New-Object System.Windows.Forms.FolderBrowserDialog
    $dlg.ShowNewFolderButton = $false
    if ($Action -eq "Install") {
        $dlg.Description = "请选择《红色警戒 3 (1.12)》游戏根目录（或 Data 文件夹）以安装 CoronaMT："
    } else {
        $dlg.Description = "请选择《红色警戒 3 (1.12)》游戏根目录（或 Data 文件夹）以卸载 CoronaMT："
    }
    $initDir = Get-DefaultInitialDir
    if ($initDir) { $dlg.SelectedPath = $initDir }

    $res = $dlg.ShowDialog($owner)
    $owner.Dispose()
    if ($res -ne [System.Windows.Forms.DialogResult]::OK) {
        exit 0
    }
    $picked = $dlg.SelectedPath
}

$dataDir = Resolve-Ra3DataDir -PickedPath $picked
if (-not $dataDir) {
    Show-Msg ("未检测到《红色警戒 3 (1.12)》游戏文件夹！`r`n`r`n所选路径：$picked`r`n未在该目录及其 Data 子目录中找到 ra3_1.12.game。`r`n请重新运行，并选择正确的红警 3 根目录（例如 B:\Red Alert 3）或 Data 文件夹。") "未检测到红警 3 目录" ([System.Windows.Forms.MessageBoxIcon]::Warning)
    exit 1
}

try {
    if ($Action -eq "Install") {
        foreach ($f in $requiredFiles) {
            Copy-Item -LiteralPath (Join-Path $scriptDir $f) -Destination (Join-Path $dataDir $f) -Force
        }
        Show-Msg ("CoronaMT v1.0 安装成功！`r`n`r`n已写入目录：$dataDir`r`n已安装文件：CoronaMT.dll、winmm.dll、CoronaMT.ini`r`n`r`n现在直接用日冕启动器或原版启动器正常启动游戏即可自动加载优化。`r`n（默认已开启单边联机安全模式，不影响联机与录像回放）") "CoronaMT 安装完成" ([System.Windows.Forms.MessageBoxIcon]::Information)
    } else {
        $removed = @()
        foreach ($f in @("CoronaMT.dll", "winmm.dll", "CoronaMT.ini", "CoronaMT.log", "CoronaMT_profile.log", "CoronaMT.old.dll")) {
            $tp = Join-Path $dataDir $f
            if (Test-Path -LiteralPath $tp -PathType Leaf) {
                Remove-Item -LiteralPath $tp -Force
                $removed += $f
            }
        }
        if ($removed.Count -eq 0) {
            Show-Msg ("该红警 3 目录中未检测到已安装的 CoronaMT 文件。`r`n目录：$dataDir") "无需卸载" ([System.Windows.Forms.MessageBoxIcon]::Information)
        } else {
            Show-Msg ("CoronaMT 已彻底卸载还原！`r`n`r`n目录：$dataDir`r`n已移除：" + ($removed -join "、")) "CoronaMT 卸载完成" ([System.Windows.Forms.MessageBoxIcon]::Information)
        }
    }
} catch [System.UnauthorizedAccessException] {
    Show-Msg ("写入目标目录权限不足：$dataDir`r`n`r`n请右键点击脚本，选择【以管理员身份运行】后重试。") "权限不足" ([System.Windows.Forms.MessageBoxIcon]::Error)
    exit 4
} catch {
    Show-Msg ("操作失败：$($_.Exception.Message)`r`n请确认游戏已完全关闭后重试。") "CoronaMT 操作失败" ([System.Windows.Forms.MessageBoxIcon]::Error)
    exit 5
}
