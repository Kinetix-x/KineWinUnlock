#requires -version 5.1
<#
  构建 KineWinUnlock 自包含包和 ZIP，输出到 dist\。
  主程序、登录组件、安装脚本及应急入口位于 app\。安装和卸载需要管理员权限。
  -Version 默认读取 Directory.Build.props，同时用于程序集与包名。
  -SkipBuild 使用现有原生组件，仍会发布 .NET 主程序。
  -FrameworkDependent 生成依赖 .NET 10 桌面运行时的精简包。
  -NoZip 只生成目录。-NoShortcut 省略启动管理面板.cmd。
  -SourceUrl 分发时填写对应版本的源码地址，写入使用说明。
#>
[CmdletBinding()]
param(
    [string]$Runtime = 'win-x64',
    [string]$Version = '',
    [switch]$SkipBuild,
    [switch]$FrameworkDependent,
    [switch]$NoZip,
    [switch]$NoShortcut,
    [string]$SourceUrl = ''
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

# 与 install.ps1 / uninstall.ps1 同一套理由：被重定向时输出 UTF-8，否则调用方解码会乱码；
# 直接跑时保留控制台自己的代码页，中文在 936 窗口里才正常。
try {
    if ([Console]::IsOutputRedirected) {
        [Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false)
    }
} catch { }

$root = Split-Path -Parent $PSScriptRoot
$dist = Join-Path $root 'dist'
if ([string]::IsNullOrWhiteSpace($Version)) {
    $props = [xml](Get-Content -LiteralPath (Join-Path $root 'Directory.Build.props') -Raw -Encoding UTF8)
    $Version = [string]$props.Project.PropertyGroup.Version
}
if ($Version -notmatch '^[0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z.-]+)?$') {
    throw "无效的版本号 $Version"
}
# 两个版本的目录名必须分开，否则先打的那个会被后打的整个覆盖——而覆盖是静默的，
# 最后只剩一个包，还看不出少了谁。自包含不带后缀（默认，也是推荐发给别人的那个），
# 依赖运行时的加 -fd，两个 zip 的名字同样区分。
$stageName = "KineWinUnlock-$Version-$Runtime" + $(if ($FrameworkDependent) { '-fd' } else { '' })
$stage = Join-Path $dist $stageName
$appDir = Join-Path $stage 'app'

function Write-Step([string]$text) { Write-Host "`n==> $text" -ForegroundColor Cyan }
function Write-Ok([string]$text)   { Write-Host "    $text" -ForegroundColor Green }
function Write-Note([string]$text) { Write-Host "    $text" -ForegroundColor Gray }
function Write-Warn([string]$text) { Write-Host "    $text" -ForegroundColor Yellow }

if ($Runtime -ne 'win-x64') {
    throw "原生凭据提供程序仅构建 x64，请使用 -Runtime win-x64。"
}

# --------------------------------------------------------------------------- 前置

Write-Host "KineWinUnlock —— 打包绿色版 ($stageName)" -ForegroundColor White

$nativeDll = Join-Path $dist 'BtwuCredProv.dll'
if (-not $SkipBuild) {
    Write-Step '构建全部（原生 + .NET）'
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'build.ps1')
    if ($LASTEXITCODE -ne 0) { throw '构建失败，打包中止。' }
} else {
    Write-Step '构建（-SkipBuild：跳过）'
}

if (-not (Test-Path $nativeDll)) {
    throw "找不到 $nativeDll。原生凭据提供程序没构建成功——没有它，绿色版装上去也解锁不了。" +
          "请先跑 scripts\build.ps1（需要 Visual Studio 生成工具的 C++ 工作负载）。"
}
Write-Ok "原生组件: $nativeDll"

$dotnet = (Get-Command dotnet -ErrorAction SilentlyContinue)
if ($null -eq $dotnet) {
    $fallback = Join-Path $env:ProgramFiles 'dotnet\dotnet.exe'
    if (Test-Path $fallback) { $dotnet = Get-Item $fallback }
}
if ($null -eq $dotnet) { throw '没找到 dotnet。请安装 .NET 10 SDK。' }

# --------------------------------------------------------------------- 发布

Write-Step "发布 ($Runtime, $(if ($FrameworkDependent) { '依赖运行时' } else { '自包含' }))"

# 整个重新来过，而不是往旧目录里叠加：dotnet publish -o 不清理陈旧文件，
# 上一版留下的 DLL 会一直躺在包里，然后被 robocopy /MIR 原样带进 Program Files。
if (Test-Path $stage) {
    # -Version 是个自由参数，而下面要递归删掉 $stage。名字对不上就直接拒绝，
    # 免得 -Version 打错一个字符就删到别的目录去。
    if ((Split-Path $stage -Leaf) -notlike 'KineWinUnlock-*') {
        throw "拒绝删除不像本脚本暂存目录的路径：$stage（目录名必须以 KineWinUnlock- 开头）"
    }
    Remove-Item $stage -Recurse -Force
}
New-Item -ItemType Directory -Force -Path $appDir | Out-Null

$publishArgs = @(
    'publish', (Join-Path $root 'src\Btwu.Agent\Btwu.Agent.csproj'),
    "-p:Version=$Version",
    '-c', 'Release',
    '-r', $Runtime,
    '-o', $appDir,
    '-v', 'minimal',
    '--nologo'
)
if ($FrameworkDependent) {
    $publishArgs += '--self-contained'; $publishArgs += 'false'
    Write-Warn '依赖运行时：目标机必须自己装 .NET 10 桌面运行时（windowsdesktop-runtime），否则双击没反应。'
} else {
    $publishArgs += '--self-contained'; $publishArgs += 'true'
}

# 不做单文件：WinForms + WinRT 投影在单文件下需要自解压到临时目录，启动更慢，
# 而且会让 System32 里的 DLL 与旁边的脚本之间多出一层不可控的路径。
$publishArgs += '-p:PublishSingleFile=false'

# 不发调试符号。它们占地方，而且 PDB 里带着构建机的源码路径。
# 用发布开关而不是发布完再删文件：少一步依赖删除权限的操作，也就少一种失败方式。
$publishArgs += '-p:DebugType=none'
$publishArgs += '-p:DebugSymbols=false'

& $dotnet.Source @publishArgs
if ($LASTEXITCODE -ne 0) { throw "dotnet publish 失败（退出码 $LASTEXITCODE）" }

$appExe = Join-Path $appDir 'KineWinUnlock.exe'
if (-not (Test-Path $appExe)) { throw "发布完成但找不到 $appExe。" }
Write-Ok $appExe

# ------------------------------------------------------------------- 组装内容

Write-Step '组装便携目录'

Copy-Item $nativeDll (Join-Path $appDir 'BtwuCredProv.dll') -Force
Write-Ok 'BtwuCredProv.dll'

# 只复制在这次安装里真有角色的脚本。install.ps1 自己会识别「上一层有 KineWinUnlock.exe」= 便携布局，
# 因此直接跑 app\scripts\install.ps1 就能装，不需要任何参数。
# build.ps1 与 package.ps1 是开发工具：前者在这里没有源码可编译，后者会把 dist\ 当成输出目录，
# 放进用户包里只会让人以为它们有用。
$runtimeScripts = @('install.ps1', 'uninstall.ps1', 'enroll.ps1')
$scriptDir = Join-Path $appDir 'scripts'
New-Item -ItemType Directory -Force -Path $scriptDir | Out-Null
foreach ($name in $runtimeScripts) {
    $source = Join-Path $PSScriptRoot $name
    if (-not (Test-Path $source)) { throw "缺少 scripts\$name——便携包不完整。" }
    Copy-Item $source $scriptDir -Force
}
Write-Ok "scripts\ ($($runtimeScripts.Count) 个脚本)"

# 应急入口：图形面板起不来时（例如组件被安全软件拦了、或者用户就想看控制台输出）走这些。
$launchers = @('install-admin.cmd', 'uninstall-admin.cmd')
$copiedLaunchers = 0
foreach ($launcher in $launchers) {
    $source = Join-Path $root $launcher
    if (Test-Path $source) {
        Copy-Item $source $appDir -Force
        $copiedLaunchers++
    } else {
        Write-Warn "缺少 $launcher（仓库里没有，跳过）"
    }
}
Write-Ok "$copiedLaunchers 个应急入口 .cmd"

# ------------------------------------------------------------------ 快捷方式

if (-not $NoShortcut) {
    Write-Step '写启动入口'

    # 复制 `启动管理面板.cmd`，而不是生成 .lnk。
    #
    # .lnk 只能存**绝对路径**（CreateShortcut 的设计如此），于是绿色包一改名、一移动、一换机器
    # 就失效——实测：双击包里的快捷方式得到「指定路径不存在」，而 KineWinUnlock.exe 明明就在旁边。
    # 绿色版的全部意义是「拷到哪儿都能用」，所以入口必须自己按 %~dp0 解析（见那个 .cmd 里的注释：
    # 它还会先把工作目录切走，免得进程的 CWD 钉住包目录、之后删不掉也改不了名）。
    Copy-Item (Join-Path $root '启动管理面板.cmd') $stage -Force
    Write-Ok '启动管理面板.cmd → app\KineWinUnlock.exe gui（路径相对本文件，可随意移动）'
}

# ------------------------------------------------------------------ 使用说明

Write-Step '写使用说明.txt'

$runtimeLine = if ($FrameworkDependent) {
    "$Runtime（依赖运行时的瘦包：目标机需要先装 .NET 10 桌面运行时）"
} else {
    "$Runtime（自包含：目标机不需要装 .NET）"
}

# GPL-3.0：分发二进制时要给出源码获取方式。没给就明说没有，而不是编一个地址出来。
if ([string]::IsNullOrWhiteSpace($SourceUrl)) {
    Write-Warn '没有传 -SourceUrl：使用说明里会写「见项目主页」。'
    Write-Warn '本项目以 GPL-3.0 发布，正式发版时请用 -SourceUrl https://github.com/<你>/<仓库>。'
    $sourceLine = '见项目主页（本包未内置地址）'
} else {
    $sourceLine = $SourceUrl
}

$readme = @"
KineWinUnlock $Version    $runtimeLine

安装与更新
解压整个目录，双击「启动管理面板.cmd」，在「管理」中选择「安装」或「更新」。
首次安装需录入 Windows 账户口令，不能使用 PIN。旧版设置沿用。

解锁方式
勾选设备并保存。任一已选设备接入即可解锁。
支持蓝牙、USB 接收器、扩展坞、USB 外设和有线外接显示器。
接收器插着就算在场。扩展坞请选择对应的 USB 集线器。显示器待机时可能仍在线。
也可勾选「无锁」。开启后，任何人都能进入当前桌面。
选中开锁磁贴后按空格、字符键、回车或点击箭头。开机和注销后仍需正常登录。

暂停与卸载
在管理面板或托盘中暂停解锁。卸载请运行 app\uninstall-admin.cmd。
命令行帮助见 app\KineWinUnlock.exe --help。

安全
本机管理员可以解密已保存的账户口令。请勿在共用电脑上使用。

GPL-3.0，许可证全文见 LICENSE。再分发时请一并提供对应源码。本程序不附带任何担保。
源码地址 $sourceLine
"@
$readmePath = Join-Path $stage '使用说明.txt'
# UTF-8 带 BOM：不带的话记事本在部分系统上仍按 ANSI 打开，中文会花掉。
$utf8Bom = New-Object System.Text.UTF8Encoding($true)
[System.IO.File]::WriteAllText($readmePath, $readme, $utf8Bom)
Write-Ok $readmePath

# 许可证全文随包走。GPL-3.0 要求分发二进制时同时给出许可证副本与源码获取方式 ——
# 少了这个文件，包里那句「以 GPL-3.0 发布」就只是一句口号。
$licenseSource = Join-Path $root 'LICENSE'
if (-not (Test-Path $licenseSource)) { throw "找不到 $licenseSource —— 包内必须带许可证全文。" }
Copy-Item $licenseSource (Join-Path $stage 'LICENSE') -Force
Write-Ok 'LICENSE（GPL-3.0 全文）'

# ------------------------------------------------------------------------ 自检

Write-Step '自检便携目录'

$required = @(
    (Join-Path $appDir 'KineWinUnlock.exe'),
    (Join-Path $appDir 'BtwuCredProv.dll'),
    (Join-Path $stage 'LICENSE'),
    (Join-Path $appDir 'scripts\install.ps1'),
    (Join-Path $appDir 'scripts\uninstall.ps1'),
    (Join-Path $stage '使用说明.txt')
)
if (-not $NoShortcut) { $required += Join-Path $stage '启动管理面板.cmd' }
$missing = @($required | Where-Object { -not (Test-Path $_) })
if ($missing.Count -gt 0) {
    foreach ($item in $missing) { Write-Warn "缺少 $item" }
    throw '便携目录不完整。'
}
foreach ($item in $required) { Write-Ok "有 $item" }

# 调试符号不该出现在用户包里。发布时已经用 DebugType=none 关掉了，这里只是确认它真的关掉了——
# 发布参数被谁改回默认值时，应该在这里响，而不是等文件被发出去。
$pdb = @(Get-ChildItem $appDir -Recurse -Filter '*.pdb' -ErrorAction SilentlyContinue)
if ($pdb.Count -gt 0) {
    Write-Warn "包里仍然有 $($pdb.Count) 个 .pdb（DebugType=none 没生效？）"
}

# 源码泄漏检查：自包含发布不会带源码，但如果发布配置被改过就会。留下就是留下。
foreach ($pattern in @('*.cs', '*.cpp', '*.h')) {
    $stray = @(Get-ChildItem $appDir -Recurse -Filter $pattern -ErrorAction SilentlyContinue)
    if ($stray.Count -gt 0) { Write-Warn "包里出现了 $pattern（$($stray.Count) 个）—— 确认一下是不是有意为之。" }
}

$totalBytes = (Get-ChildItem $stage -Recurse -File | Measure-Object -Property Length -Sum).Sum
Write-Ok ("文件夹大小: {0:N1} MB" -f ($totalBytes / 1MB))

# -------------------------------------------------------------------------- zip

if (-not $NoZip) {
    Write-Step '压缩成 zip'
    $zipPath = Join-Path $dist "$stageName.zip"
    if (Test-Path $zipPath) { Remove-Item $zipPath -Force }

    # 三条结论都来自踩过的坑，都体现在下面这几行里：
    #   · Compress-Archive 走 System.IO.Compression，不依赖外部工具，也不需要加载任何程序集
    #     （System.IO.Compression.FileSystem 不会自动解析，加载它要 Add-Type）。
    #   · 它压缩的是文件夹里的内容，所以解压出来就是 stage 目录的内容本身。
    #   · 进度条必须静音，而且必须写 $global:：脚本作用域里的 $ProgressPreference 对模块里的 cmdlet
    #     无效（模块有自己的 SessionState，只认 global）。压 140 MB 的目录能刷出几十兆噪声。
    $previousProgress = $global:ProgressPreference
    $global:ProgressPreference = 'SilentlyContinue'
    try {
        Compress-Archive -Path (Join-Path $stage '*') -DestinationPath $zipPath -CompressionLevel Optimal
    } finally {
        $global:ProgressPreference = $previousProgress
    }

    if (-not (Test-Path $zipPath)) { throw "压缩失败：$zipPath 没有生成。" }
    Write-Ok ("$zipPath  ({0:N1} MB)" -f ((Get-Item $zipPath).Length / 1MB))
}

# --------------------------------------------------------------------------- 收尾

Write-Host ''
Write-Host '打包完成。' -ForegroundColor Green
Write-Host ''
Write-Host "  便携文件夹: $stage"
if (-not $NoZip) { Write-Host "  zip:        $(Join-Path $dist "$stageName.zip")" }
Write-Host ''
Write-Host '  在别的机器上用：'
Write-Host '    1) 整个文件夹复制过去（不要只挑 exe —— 旁边的 BtwuCredProv.dll 是必需的）；'
Write-Host '    2) 双击「启动管理面板.cmd」；'
Write-Host '    3) 面板「管理」→「安装」：第一次会让你选解锁方式并录入口令，一次 UAC 做完；'
Write-Host '       在「解锁方式」中选择后点「保存」。'
Write-Host ''
if ($FrameworkDependent) {
    Write-Host '  注意：这是「依赖运行时」的瘦包，目标机必须先装 .NET 10 桌面运行时。' -ForegroundColor Yellow
    Write-Host ''
}
