<#
.SYNOPSIS
  6glive desk 一键发布：编译 → 打包 → 签名 → 上传 → 公网验签。

.DESCRIPTION
  把原来手工的 5 步收敛成一条命令，任一步失败立即停止并打印原因：
    1. xmake 配置 + 编译（带版本号校验）
    2. NSIS 打包
    3. 生成并签名 version.json（Ed25519，密钥在 E:\工具\6glive-keys）
    4. 上传安装包 / latest.exe / version.json（自动备份旧文件）
    5. 从公网拉回 version.json 验签 + 下载安装包校验 sha256
    6. 追加发布记录到 E:\工具\6glive-发布记录.md

.PARAMETER Version
  版本号，例如 1.7.55；日期后缀自动补成 1.7.55-20261129。
  也可以直接给完整版本 1.7.55-20261129。

.PARAMETER Notes
  更新说明（写进 version.json 的 releaseNotes 和发布记录）。

.PARAMETER SkipBuild
  跳过编译（复用已有 6glive-desk.exe），只打包 + 签名 + 上传。

.PARAMETER SkipUpload
  只编译打包签名，不上传。

.PARAMETER DryRun
  全流程跑到签名和本地验签为止，不上传、不写发布记录。

.PARAMETER Force
  服务端已有同版本时仍然覆盖上传。

.EXAMPLE
  .\release.ps1 -Version 1.7.55 -Notes "修复 XXX"
  .\release.ps1 -Version 1.7.55 -SkipBuild -DryRun
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Version,
    [string]$Notes = "",
    [switch]$SkipBuild,
    [switch]$SkipUpload,
    [switch]$DryRun,
    [switch]$Force
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

# ---------------------------------------------------------------- 配置
$RepoRoot      = $PSScriptRoot
$Xmake         = Join-Path $env:USERPROFILE 'xmake\xmake.exe'
$XmakeGlobal   = 'E:\xmake-global'
$PublicKey     = 'fe8630a06e8de3f693553bacfc3249e6042a08f6ce11e918268f38ad427bb2cf'
$PrivateKey    = 'E:\工具\6glive-keys\6glive-update-private.pem'
$Nsis          = 'C:\Program Files (x86)\NSIS\makensis.exe'
$DeployHost    = 'root@101.201.118.47'
$SshKey        = Join-Path $env:USERPROFILE '.ssh\id_ed25519_mall_deploy'
$UpdatesDir    = '/www/wwwroot/desk.6glive.com/updates'
$BaseUrl       = 'https://desk.6glive.com/updates'
$ReleaseLog    = 'E:\工具\6glive-发布记录.md'
$TempDir       = Join-Path $env:TEMP '6glive-release'
$WindowsDir    = Join-Path $RepoRoot 'apps\desktop\scripts\windows'

# ---------------------------------------------------------------- 小工具
$script:StepIndex = 0
function Write-Step([string]$Text) {
    $script:StepIndex++
    Write-Host ""
    Write-Host ("[{0}] {1}" -f $script:StepIndex, $Text) -ForegroundColor Cyan
}
function Write-Ok([string]$Text) { Write-Host "    OK  $Text" -ForegroundColor Green }
function Write-Info([string]$Text) { Write-Host "        $Text" -ForegroundColor DarkGray }
function Fail([string]$Text) {
    Write-Host ""
    Write-Host "发布失败：$Text" -ForegroundColor Red
    exit 1
}
function Invoke-Checked([string]$Exe, [string[]]$Arguments, [string]$What) {
    & $Exe @Arguments
    if ($LASTEXITCODE -ne 0) { Fail "$What 失败（exit $LASTEXITCODE）" }
}
function ConvertTo-WslPath([string]$Path) {
    $full = [System.IO.Path]::GetFullPath($Path)
    $drive = $full.Substring(0, 1).ToLowerInvariant()
    return "/mnt/$drive" + $full.Substring(2).Replace('\', '/')
}
function Invoke-OpenSsl([string[]]$Arguments) {
    $output = & wsl.exe -d Ubuntu -u root -- openssl @Arguments 2>&1
    if ($LASTEXITCODE -ne 0) { Fail "openssl 调用失败：$($output -join ' ')" }
    return $output
}

# ---------------------------------------------------------------- 版本与前置检查
if ($Version -notmatch '^\d+\.\d+\.\d+(-[0-9A-Za-z]+)?$') {
    Fail "版本号格式不对：$Version（示例 1.7.55 或 1.7.55-20261129）"
}
$baseVersion = ($Version -split '-')[0]
$dateSuffix = Get-Date -Format 'yyyyMMdd'
$fullVersion = if ($Version -match '-') { $Version } else { "$Version-$dateSuffix" }
$numericVersion = "$baseVersion.0"
$installerName = "6glive-desk-win-x64-v$fullVersion.exe"
$installerPath = Join-Path $WindowsDir $installerName

Write-Host "6glive desk 发布" -ForegroundColor White
Write-Info "版本      $fullVersion（numeric $numericVersion）"
Write-Info "安装包    $installerName"
Write-Info "上传目录  $DeployHost`:$UpdatesDir"

if (-not (Test-Path $Xmake)) { Fail "找不到 xmake：$Xmake" }
if (-not (Test-Path $Nsis)) { Fail "找不到 makensis：$Nsis" }
if (-not (Test-Path $PrivateKey)) { Fail "找不到签名私钥：$PrivateKey" }
if (-not (Test-Path $SshKey)) { Fail "找不到 SSH 私钥：$SshKey" }
New-Item -ItemType Directory -Path $TempDir -Force | Out-Null

# 服务端版本冲突检查（同版本重复发布会覆盖，需要 -Force）
if (-not $DryRun -and -not $SkipUpload -and -not $Force) {
    $served = ssh -o BatchMode=yes -i $SshKey $DeployHost "python3 -c `"import json;print(json.load(open('$UpdatesDir/version.json'))['version'])`" 2>/dev/null" 2>$null
    if ($served -eq $fullVersion) {
        Fail "服务端已经是 $fullVersion；确认要覆盖请加 -Force"
    }
}

# ---------------------------------------------------------------- 1. 编译
if ($SkipBuild) {
    Write-Step "跳过编译（-SkipBuild）"
    $exePath = Join-Path $RepoRoot 'build\windows\x64\release\6glive-desk.exe'
    if (-not (Test-Path $exePath)) {
        $exePath = Get-ChildItem -Path (Join-Path $RepoRoot 'build') -Recurse -Filter '6glive-desk.exe' -ErrorAction SilentlyContinue |
            Sort-Object LastWriteTime -Descending | Select-Object -First 1 -ExpandProperty FullName
    }
    if (-not $exePath -or -not (Test-Path $exePath)) { Fail "找不到已编译的 6glive-desk.exe（先去掉 -SkipBuild 跑一次）" }
    # -SkipBuild 复用的是已有二进制：版本号必须已经烧进去，否则会把旧版本的 exe
    # 打包成新版本号发出去（1.7.68 就踩过这个坑）。
    $builtVersion = (Get-Item $exePath).VersionInfo.FileVersion
    if ($builtVersion -ne $baseVersion) {
        Fail "已有二进制的版本是 $builtVersion，与请求的 $baseVersion 不一致；请去掉 -SkipBuild 重新编译"
    }
    Write-Ok "复用 $exePath（版本 $builtVersion）"
} else {
    Write-Step "编译 6glive-desk.exe（版本 $baseVersion）"
    $env:XMAKE_GLOBALDIR = $XmakeGlobal
    Push-Location $RepoRoot
    try {
        Invoke-Checked $Xmake @('f', '-y', '--mode=release', "--CROSSDESK_VERSION=$baseVersion",
            "--CROSSDESK_UPDATE_PUBLIC_KEY=$PublicKey") 'xmake 配置'
        Invoke-Checked $Xmake @('b', '-y', 'crossdesk') 'xmake 编译'
    } finally {
        Pop-Location
    }
    Write-Ok "编译完成"
}

# ---------------------------------------------------------------- 2. 打包
Write-Step "NSIS 打包 $installerName"
Push-Location $WindowsDir
try {
    Invoke-Checked $Nsis @("/DVERSION=$fullVersion", "/DVERSION_NUMERIC=$numericVersion", 'nsis_script.nsi') 'NSIS 打包'
} finally {
    Pop-Location
}
if (-not (Test-Path $installerPath)) { Fail "打包后找不到 $installerName" }
$installer = Get-Item $installerPath
if ($installer.Length -lt 10MB) { Fail "安装包只有 $([math]::Round($installer.Length/1MB,1)) MB，明显不完整" }
$sha256 = (Get-FileHash $installerPath -Algorithm SHA256).Hash.ToLowerInvariant()
$size = [int64]$installer.Length
Write-Ok "$([math]::Round($size/1MB,1)) MB  sha256=$sha256"

# ---------------------------------------------------------------- 3. 签名
Write-Step "生成并签名 version.json"
if (-not $Notes) { $Notes = "6glive desk $fullVersion" }

$url = "$BaseUrl/$installerName"
# 字段顺序固定、无空格：签名覆盖的就是这段字节，不能改格式。
$payload = '{"filename":"' + $installerName + '","platform":"windows-x64","schema":1,"sha256":"' +
    $sha256 + '","size":' + $size + ',"url":"' + $url + '","version":"' + $fullVersion + '"}'
$payloadPath = Join-Path $TempDir 'payload.json'
$signaturePath = Join-Path $TempDir 'signature.bin'
[System.IO.File]::WriteAllBytes($payloadPath, [System.Text.Encoding]::UTF8.GetBytes($payload))

Invoke-OpenSsl @('pkeyutl', '-sign', '-rawin', '-inkey', (ConvertTo-WslPath $PrivateKey),
    '-in', (ConvertTo-WslPath $payloadPath), '-out', (ConvertTo-WslPath $signaturePath)) | Out-Null
$signatureBytes = [System.IO.File]::ReadAllBytes($signaturePath)
if ($signatureBytes.Length -ne 64) { Fail "签名长度异常：$($signatureBytes.Length) 字节" }
$signatureHex = -join ($signatureBytes | ForEach-Object { $_.ToString('x2') })

$escapedPayload = $payload.Replace('\', '\\').Replace('"', '\"')
$manifest = @"
{
  "latest_version": "$fullVersion",
  "version": "$fullVersion",
  "releaseDate": "$(Get-Date -Format 'yyyy-MM-dd')",
  "patch": 0,
  "releaseName": "6glive desk $fullVersion",
  "releaseNotes": "$($Notes.Replace('\', '\\').Replace('"', '\"'))",
  "tagName": "v$fullVersion",
  "downloads": {
    "windows-x64": {
      "url": "$url",
      "filename": "$installerName",
      "version": "$fullVersion",
      "releaseDate": "$(Get-Date -Format 'yyyy-MM-dd')",
      "size": $size,
      "sha256": "$sha256",
      "update": {
        "payload": "$escapedPayload",
        "signature": "$signatureHex"
      }
    }
  }
}
"@
$manifestPath = Join-Path $TempDir 'version.json'
[System.IO.File]::WriteAllText($manifestPath, $manifest, (New-Object System.Text.UTF8Encoding($false)))
Write-Ok "version.json 已生成"

# 本地验签（私钥推出的公钥必须与客户端内置一致）
Write-Step "本地验签"
$publicDer = Join-Path $TempDir 'public.der'
Invoke-OpenSsl @('pkey', '-in', (ConvertTo-WslPath $PrivateKey), '-pubout', '-outform', 'DER',
    '-out', (ConvertTo-WslPath $publicDer)) | Out-Null
$der = [System.IO.File]::ReadAllBytes($publicDer)
$derHex = -join ($der | ForEach-Object { $_.ToString('x2') })
if ($derHex -ne "302a300506032b6570032100$PublicKey") { Fail "私钥与客户端内置公钥不匹配" }
$verify = Invoke-OpenSsl @('pkeyutl', '-verify', '-rawin', '-pubin', '-inkey', (ConvertTo-WslPath $publicDer),
    '-keyform', 'DER', '-in', (ConvertTo-WslPath $payloadPath), '-sigfile', (ConvertTo-WslPath $signaturePath))
if (($verify -join ' ') -notmatch 'Signature Verified Successfully') { Fail "本地验签失败：$($verify -join ' ')" }
Write-Ok "公钥 $PublicKey"
Write-Ok "Signature Verified Successfully"

if ($DryRun) {
    Write-Step "DryRun：跳过上传"
    Write-Info "将上传 $installerName（$size 字节）"
    Write-Info "将上传 version.json"
    Write-Info "清单：$manifestPath"
    Write-Host ""
    Write-Host "DryRun 完成，签名与本地验签均通过。" -ForegroundColor Green
    exit 0
}
if ($SkipUpload) {
    Write-Host ""
    Write-Host "已打包签名（-SkipUpload），未上传。" -ForegroundColor Yellow
    Write-Info "安装包 $installerPath"
    Write-Info "清单   $manifestPath"
    exit 0
}

# ---------------------------------------------------------------- 4. 上传
Write-Step "上传到服务端（先备份旧文件）"
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
ssh -o BatchMode=yes -i $SshKey $DeployHost "cd $UpdatesDir && cp -a version.json version.json.bak-$stamp && cp -a 6glive-desk-win-x64-latest.exe 6glive-desk-win-x64-latest.exe.bak-$stamp"
if ($LASTEXITCODE -ne 0) { Fail "服务端备份失败" }
Write-Ok "已备份 version.json / latest.exe"

scp -o BatchMode=yes -i $SshKey $installerPath "${DeployHost}:$UpdatesDir/$installerName"
if ($LASTEXITCODE -ne 0) { Fail "安装包上传失败" }
scp -o BatchMode=yes -i $SshKey $manifestPath "${DeployHost}:$UpdatesDir/version.json"
if ($LASTEXITCODE -ne 0) { Fail "version.json 上传失败" }
ssh -o BatchMode=yes -i $SshKey $DeployHost "cd $UpdatesDir && cp -f $installerName 6glive-desk-win-x64-latest.exe && sha256sum $installerName 6glive-desk-win-x64-latest.exe"
if ($LASTEXITCODE -ne 0) { Fail "latest.exe 更新失败" }
Write-Ok "已上传并更新 latest.exe"

# ---------------------------------------------------------------- 5. 公网验收
Write-Step "公网验收（拉回清单 + 下载安装包）"
$servedManifest = Invoke-RestMethod -NoProxy -Uri "$BaseUrl/version.json" -TimeoutSec 30
if ($servedManifest.version -ne $fullVersion) {
    Fail "公网 version.json 版本是 $($servedManifest.version)，期望 $fullVersion（可能有 CDN 缓存）"
}
$servedItem = $servedManifest.downloads.'windows-x64'
if ($servedItem.sha256 -ne $sha256) { Fail "公网清单 sha256 与本地不一致" }
$servedPayloadPath = Join-Path $TempDir 'served-payload.json'
$servedSigPath = Join-Path $TempDir 'served-sig.bin'
[System.IO.File]::WriteAllBytes($servedPayloadPath, [System.Text.Encoding]::UTF8.GetBytes($servedItem.update.payload))
$servedSigBytes = [byte[]]::new([int]($servedItem.update.signature.Length / 2))
for ($i = 0; $i -lt $servedSigBytes.Length; $i++) {
    $servedSigBytes[$i] = [Convert]::ToByte($servedItem.update.signature.Substring($i * 2, 2), 16)
}
[System.IO.File]::WriteAllBytes($servedSigPath, $servedSigBytes)
$servedVerify = Invoke-OpenSsl @('pkeyutl', '-verify', '-rawin', '-pubin', '-inkey', (ConvertTo-WslPath $publicDer),
    '-keyform', 'DER', '-in', (ConvertTo-WslPath $servedPayloadPath), '-sigfile', (ConvertTo-WslPath $servedSigPath))
if (($servedVerify -join ' ') -notmatch 'Signature Verified Successfully') { Fail "公网清单验签失败：$($servedVerify -join ' ')" }
Write-Ok "公网清单验签通过（$($servedManifest.version)）"

$downloadPath = Join-Path $TempDir $installerName
Invoke-WebRequest -NoProxy -Uri "$BaseUrl/$installerName" -OutFile $downloadPath -TimeoutSec 900
$downloadHash = (Get-FileHash $downloadPath -Algorithm SHA256).Hash.ToLowerInvariant()
if ($downloadHash -ne $sha256) { Fail "下载的安装包 sha256 不一致：$downloadHash" }
$downloadSize = (Get-Item $downloadPath).Length
if ($downloadSize -ne $size) { Fail "下载大小不一致：$downloadSize / $size" }
Remove-Item $downloadPath -Force -ErrorAction SilentlyContinue
Write-Ok "安装包下载完整（$size 字节，sha256 一致）"

# ---------------------------------------------------------------- 6. 发布记录
Write-Step "写发布记录"
$fence = [string]::new([char]96, 3)
$entry = @(
    "",
    "## $fullVersion（$(Get-Date -Format 'yyyy-MM-dd HH:mm')）",
    "",
    $fence,
    "安装包  6glive-desk-win-x64-v$fullVersion.exe",
    "大小    $size",
    "sha256  $sha256",
    "签名    Ed25519 验签通过（公钥 $PublicKey）",
    "说明    $Notes",
    "状态    已上传并公网验收",
    $fence,
    ""
) -join [Environment]::NewLine
Add-Content -Path $ReleaseLog -Value $entry -Encoding utf8
Write-Ok $ReleaseLog

Write-Host ""
Write-Host "发布完成：$fullVersion" -ForegroundColor Green
Write-Info "安装包 https://desk.6glive.com/updates/$installerName"
Write-Info "客户端「检查更新」应能看到这一版"
