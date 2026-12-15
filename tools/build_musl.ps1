param(
  [Parameter(Mandatory=$true)][string]$Out,
  [string]$ModDir = '',            # 传了就按 APK 版布局编（SF_MODDIR 指向 payload）
  [string]$ZlibDir = '',           # zlib 源码目录；给了且没有 libz.a 就现编
  [switch]$Setup,                  # 下载并解压 musl 交叉工具链
  [switch]$Force                   # 工具链缺失时不回退，直接失败
)

# 用 musl 静态链接编 socfreqd（体积约为 bionic 版的三分之一）。
#
# 为什么不是直接调 musl.cc 的 aarch64-linux-musl-gcc：那套工具链是给
# Linux/ARM64 主机用的 ELF，Windows 上跑不了（Exec format error）。
# 这里改成 **NDK 的 clang 当编译器 + musl 的 sysroot 当目标库**：
#   --target=aarch64-linux-musl --sysroot=<musl>/aarch64-linux-musl
#   -B/-L <musl>/lib/gcc/aarch64-linux-musl/<ver>/   ← crtbeginT.o 和 libgcc.a
# 少了 -B/-L 这两项，clang 会按 GCC 布局找不到 crtbeginT.o，报的是
# "cannot open crtbeginT.o"，跟 musl 本身没关系。
#
# zlib：musl 工具链不带 libz.a，得用同一套 clang+sysroot 从源码编一份。
#
# 编译级别固定 -O1：上游踩过 -O2/-Os 把 appinfo.c 的 label/icon 优化坏
# （合成夹具测不出来，真机全空）。-O1 与 -O2 体积只差十几字节。

$ErrorActionPreference = 'Continue'

# 传相对路径时先转绝对：后面调 check_loadable.ps1 是另起进程，
# 它按自己的 CWD 解析相对路径，会报"找不到文件"却不影响产物，容易误判成构建失败。
if(-not [System.IO.Path]::IsPathRooted($Out)){ $Out = Join-Path (Get-Location).Path $Out }

function Fail($m){ "FAIL $m"; exit 1 }

function Find-Clang {
  $roots = @()
  foreach($e in @($env:ANDROID_NDK_HOME, $env:ANDROID_NDK_ROOT)){ if($e){ $roots += $e } }
  if($env:ANDROID_HOME){ $roots += (Join-Path $env:ANDROID_HOME 'ndk') }
  if($env:LOCALAPPDATA){ $roots += (Join-Path $env:LOCALAPPDATA 'Android\Sdk\ndk') }
  foreach($r in ($roots | Select-Object -Unique)){
    if(-not (Test-Path $r)){ continue }
    $cands = @($r)
    $cands += (Get-ChildItem $r -Directory -ErrorAction SilentlyContinue |
               Where-Object { Test-Path (Join-Path $_.FullName 'toolchains') } |
               ForEach-Object { $_.FullName })
    foreach($c in $cands){
      $p = Join-Path $c 'toolchains\llvm\prebuilt\windows-x86_64\bin\clang.exe'
      if(Test-Path $p){ return $p }
    }
  }
  return $null
}

function Get-MuslHome {
  $cands = @()
  if($env:SOC_MUSL_HOME){ $cands += $env:SOC_MUSL_HOME }
  if($env:LOCALAPPDATA){ $cands += (Join-Path $env:LOCALAPPDATA 'socfreqcap-musl\aarch64-linux-musl-cross') }
  foreach($c in $cands){
    if($c -and (Test-Path (Join-Path $c 'aarch64-linux-musl\lib\libc.a'))){ return $c }
  }
  return $null
}

if($Setup -and -not (Get-MuslHome)){
  $dest = Join-Path $env:LOCALAPPDATA 'socfreqcap-musl'
  New-Item -ItemType Directory -Force -Path $dest | Out-Null
  $tgz = Join-Path $dest 'aarch64-linux-musl-cross.tgz'
  if(-not (Test-Path $tgz)){
    '=== 下载 musl 交叉工具链（约 103 MB）==='
    $ProgressPreference = 'SilentlyContinue'
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
    Invoke-WebRequest -Uri 'https://musl.cc/aarch64-linux-musl-cross.tgz' -OutFile $tgz -UserAgent 'Mozilla/5.0'
  }
  '=== 解压 ==='
  # Windows 默认不允许普通用户建符号链接，用 Python 的 tarfile 容错解
  $py = 'E:/WorkBuddyData/.workbuddy/binaries/python/versions/3.13.12/python.exe'
  if(Test-Path $py){
    & $py -c "import tarfile,sys;tarfile.open(sys.argv[1]).extractall(sys.argv[2])" $tgz $dest
  } else {
    & tar -xzf $tgz -C $dest
  }
}

$muslHome = Get-MuslHome
if(-not $muslHome){
  if($Force){ Fail '找不到 musl 工具链（设 SOC_MUSL_HOME 或加 -Setup 自动下载）' }
  'SKIP 没有 musl 工具链，回退 bionic'
  exit 2
}

$sysroot = Join-Path $muslHome 'aarch64-linux-musl'
$gccRoot = Get-ChildItem (Join-Path $muslHome 'lib\gcc\aarch64-linux-musl') -Directory -ErrorAction SilentlyContinue |
           Select-Object -First 1
if(-not $gccRoot){ Fail "找不到 libgcc 目录（$muslHome\lib\gcc\aarch64-linux-musl）" }
$gccDir = $gccRoot.FullName

$cc = Find-Clang
if(-not $cc){ Fail '找不到 NDK 的 clang.exe' }

$moduleDir = Split-Path $PSScriptRoot -Parent
$sources = @(
  (Join-Path $moduleDir 'src\socfreqd.c'),
  (Join-Path $moduleDir 'src\sf_sys.c'),
  (Join-Path $moduleDir 'src\sf_journal.c'),
  (Join-Path $moduleDir 'src\sf_backend.c'),
  (Join-Path $moduleDir 'src\sf_gpu.c'),
  (Join-Path $moduleDir 'src\sf_fsm.c'),
  (Join-Path $moduleDir 'src\sf_fg.c'),
  (Join-Path $moduleDir 'src\sf_caps.c'),
  (Join-Path $moduleDir 'src\sf_cli.c'),
  (Join-Path $moduleDir 'src\icon.c'),
  (Join-Path $moduleDir 'src\appinfo.c'),
  (Join-Path $moduleDir 'src\adapt.c'),
  (Join-Path $moduleDir 'tools\musl_shim\prop_shim.c')
)
foreach($f in $sources){ if(-not (Test-Path $f)){ Fail "缺少源码 $f" } }

# libz.a：编一次缓存到工具链目录，后面直接复用
$libz = Join-Path $muslHome 'libz.a'
$zinc = Join-Path $muslHome 'include'
if(-not (Test-Path (Join-Path $zinc 'zlib.h'))){
  if($ZlibDir -and (Test-Path (Join-Path $ZlibDir 'zlib.h'))){
    New-Item -ItemType Directory -Force -Path $zinc | Out-Null
    Copy-Item (Join-Path $ZlibDir 'zlib.h') $zinc -Force
    Copy-Item (Join-Path $ZlibDir 'zconf.h') $zinc -Force
  } elseif(-not (Test-Path $libz)){
    Fail '没有 libz.a 也没有 zlib 头文件：第一次构建请给 -ZlibDir'
  }
}
if(-not (Test-Path $libz)){
  if(-not $ZlibDir -or -not (Test-Path $ZlibDir)){ Fail '没有 libz.a，且没给 -ZlibDir 编 zlib' }
  $obj = Join-Path $muslHome 'zobj'
  New-Item -ItemType Directory -Force -Path $obj | Out-Null
  foreach($f in @('adler32','crc32','inffast','inflate','inftrees','zutil')){
    & $cc --target=aarch64-linux-musl --sysroot="$sysroot" -O1 -c (Join-Path $ZlibDir "$f.c") -o (Join-Path $obj "$f.o")
    if($LASTEXITCODE -ne 0){ Fail "zlib 编译失败：$f.c" }
  }
  $ar = Join-Path (Split-Path $cc -Parent) 'llvm-ar.exe'
  & $ar rcs $libz (Get-ChildItem $obj -Filter *.o | ForEach-Object { $_.FullName })
  if($LASTEXITCODE -ne 0){ Fail 'libz.a 打包失败' }
}

$outDir = Split-Path $Out -Parent
if($outDir -and -not (Test-Path $outDir)){ New-Item -ItemType Directory -Force -Path $outDir | Out-Null }

$extra = @()
if($ModDir -ne ''){
  $hdr = Join-Path ([System.IO.Path]::GetTempPath()) 'sf_app_paths.h'
  @('/* 由 build_musl.ps1 生成，勿手改 */','#ifndef SF_APP_PATHS_H',
    '#define SF_APP_PATHS_H', ('#define SF_MODDIR "' + $ModDir + '"'), '#endif') |
    Set-Content -Path $hdr -Encoding ASCII
  $extra += @('-include', $hdr)
}

'=== 编译（musl 静态）==='
"sysroot : $sysroot"
"clang   : $cc"
if($ModDir){ "SF_MODDIR: $ModDir" }

$cflags = @('--target=aarch64-linux-musl', "--sysroot=$sysroot",
            "-B$gccDir\", "-L$gccDir\",
            '-O1','-static','-s','-pthread','-Wall','-Wextra',
            '-Wl,-z,max-page-size=16384',
            '-I', (Join-Path $moduleDir 'tools\musl_shim'),
            '-I', (Join-Path $moduleDir 'src'),
            '-I', $zinc) + $extra + @('-o', $Out) + $sources + @("-L$muslHome", '-lz')
& $cc @cflags 2>&1 | Out-String
if($LASTEXITCODE -ne 0){ Fail '编译失败' }
if(-not (Test-Path $Out)){ Fail '没有产出二进制' }

'=== 加载期自检（musl 判据）==='
& (Join-Path $moduleDir 'tools\check_loadable.ps1') $Out musl 2>&1 | Out-String
if($LASTEXITCODE -ne 0){ 'FAIL 加载期自检未通过'; exit 1 }

$sz = (Get-Item $Out).Length
"OK $Out  $([math]::Round($sz/1KB)) KB"
