param(
    [Parameter(Mandatory = $true)][string]$PepperDir,
    [Parameter(Mandatory = $true)][string]$MbedTlsDir,
    [Parameter(Mandatory = $true)][string]$PicotlsDir,
    [Parameter(Mandatory = $true)][string]$PicoquicDir,
    [string]$NinjaExe = 'ninja',
    [string]$OutDir = ''
)
$ErrorActionPreference = 'Stop'

$projectRoot = Split-Path -Parent $PSScriptRoot
$naclCfgDir = Join-Path $projectRoot 'native\quic'
$compatInc = Join-Path $naclCfgDir 'compat_inc'
if (-not $OutDir) { $OutDir = Join-Path $projectRoot 'build\arm-nacl' }
$objDir = Join-Path $OutDir 'obj'
$libDir = Join-Path $OutDir 'lib'
New-Item -ItemType Directory -Force -Path $objDir, $libDir | Out-Null

$gcc = Join-Path $PepperDir 'toolchain\win_arm_newlib\bin\arm-nacl-gcc.exe'
$ar  = Join-Path $PepperDir 'toolchain\win_arm_newlib\bin\arm-nacl-ar.exe'
$newlibInc = Join-Path $PepperDir 'include\newlib'

foreach ($required in @($gcc, $ar, $MbedTlsDir, $PicotlsDir, $PicoquicDir)) {
    if (-not (Test-Path -LiteralPath $required)) { throw "Required path not found: $required" }
}

function NormPath([string]$p) { return ($p -replace '\\', '/') }
function NinjaEsc([string]$p) { return ($p -replace ':', '$:') }

$gccN = NormPath $gcc
$arN  = NormPath $ar
$naclCfgN = NormPath $naclCfgDir
$compatN  = NormPath $compatInc
$newlibN  = NormPath $newlibInc
$mbedN    = NormPath $MbedTlsDir
$ptlsN    = NormPath $PicotlsDir
$pqN      = NormPath $PicoquicDir

$mbedSrcs = Get-ChildItem (Join-Path $MbedTlsDir 'library') -Filter '*.c' |
    Where-Object { $_.Name -notin @('net_sockets.c', 'timing.c') } |
    Sort-Object Name | ForEach-Object { "library/$($_.Name)" }

$ptlsSrcs = @('lib/picotls.c', 'lib/pembase64.c', 'lib/asn1.c', 'lib/hpke.c')

$pqCoreNames = @(
    'bbr.c','bbr1.c','bytestream.c','cc_common.c','cubic.c','c4.c',
    'dualq_aqm.c','ech.c','error_names.c','fastcc.c','frames.c','frame_names.c',
    'intformat.c','logger.c','logwriter.c','loss_recovery.c','newreno.c',
    'pacing.c','packet.c','packet_names.c','paths.c','performance_log.c',
    'picohash.c','picoquic_lb.c','picoquic_mbedtls.c','picosplay.c',
    'port_blocking.c','prague.c','qmux.c','quicctx.c',
    'register_all_cc_algorithms.c','sacks.c','scone.c','sender.c',
    'sim_link.c','siphash.c','spinbit.c','streams.c','ticket_store.c',
    'timing.c','tls_api.c','token_store.c','tp_names.c','transport.c',
    'unified_log.c','util.c'
)
$pqRelSrcs = @()
foreach ($n in $pqCoreNames) {
    if (Test-Path (Join-Path $PicoquicDir "picoquic\$n")) { $pqRelSrcs += "picoquic/$n" }
}
$pqRelSrcs += 'picoquic_mbedtls/ptls_mbedtls.c'
$pqRelSrcs += 'picoquic_mbedtls/ptls_mbedtls_sign.c'
foreach ($n in @('h3zero.c','h3zero_common.c','h3zero_client.c','h3zero_server.c','h3zero_uri.c','h3zero_url_template.c','demoserver.c','webtransport.c')) {
    if (Test-Path (Join-Path $PicoquicDir "picohttp\$n")) { $pqRelSrcs += "picohttp/$n" }
}

# Note: arm-nacl-gcc 4.9.2 on Windows hits ICE with -Wall; compile with -O2 -w.
# Compile from each source root using relative paths so no absolute host paths are embedded in __FILE__.
$commonFlags = '-O2 -w -DNDEBUG -fno-strict-aliasing -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L -DMBEDTLS_USER_CONFIG_FILE=\"mbedtls_nacl_config.h\"'
$mbedFlags = "-std=gnu99 $commonFlags -I$naclCfgN -Iinclude -Ilibrary"
$ptlsFlags = "-std=gnu11 $commonFlags -DPTLS_WITHOUT_OPENSSL -DPTLS_WITHOUT_FUSION -I$naclCfgN -Iinclude -I$mbedN/include -I$compatN -I$newlibN"
$pqFlags   = "-std=gnu11 -include pthread.h $commonFlags -DPICOQUIC_WITH_MBEDTLS -DPTLS_WITHOUT_OPENSSL -DPTLS_WITHOUT_FUSION -DDISABLE_DEBUG_PRINTF -I$naclCfgN -Ipicoquic -Ipicoquic_mbedtls -Ipicohttp -Ic4/src -I$ptlsN/include -I$mbedN/include -I$compatN -I$newlibN"
$shimFlags = "-std=gnu11 -include pthread.h $commonFlags -DPICOQUIC_WITH_MBEDTLS -DPTLS_WITHOUT_OPENSSL -DPTLS_WITHOUT_FUSION -DDISABLE_DEBUG_PRINTF -Inative/quic -I$compatN -I$newlibN"

$lines = New-Object System.Collections.Generic.List[string]
$lines.Add('rule cc_mbed')
$lines.Add("  command = cmd /c `"cd /d $MbedTlsDir && $gccN $mbedFlags -c `$rel -o `$out`"")
$lines.Add('  description = CC(mbed) $rel')
$lines.Add('')
$lines.Add('rule cc_ptls')
$lines.Add("  command = cmd /c `"cd /d $PicotlsDir && $gccN $ptlsFlags -c `$rel -o `$out`"")
$lines.Add('  description = CC(ptls) $rel')
$lines.Add('')
$lines.Add('rule cc_pq')
$lines.Add("  command = cmd /c `"cd /d $PicoquicDir && $gccN $pqFlags -c `$rel -o `$out`"")
$lines.Add('  description = CC(pq) $rel')
$lines.Add('')
$lines.Add('rule cc_shim')
$lines.Add("  command = cmd /c `"cd /d $projectRoot && $gccN $shimFlags -c `$rel -o `$out`"")
$lines.Add('  description = CC(shim) $rel')
$lines.Add('')
$lines.Add('rule ar_lib')
$lines.Add("  command = $arN rcs `$out `$in")
$lines.Add('  description = AR $out')
$lines.Add('')

function AddRelObjs([string]$srcRoot, [string[]]$relPaths, [string]$prefix, [string]$ruleName) {
    $objs = @()
    foreach ($rel in $relPaths) {
        $abs = NormPath (Join-Path $srcRoot ($rel -replace '/', '\'))
        $base = [System.IO.Path]::GetFileNameWithoutExtension($rel)
        $o = NormPath (Join-Path $objDir "${prefix}_${base}.o")
        $lines.Add("build $(NinjaEsc $o): $ruleName $(NinjaEsc $abs)")
        $lines.Add("  rel = $rel")
        $objs += $o
    }
    return $objs
}

$mbedObjs = AddRelObjs $MbedTlsDir $mbedSrcs 'mb' 'cc_mbed'
$ptlsObjs = AddRelObjs $PicotlsDir $ptlsSrcs 'pt' 'cc_ptls'
$pqObjs   = AddRelObjs $PicoquicDir $pqRelSrcs 'pq' 'cc_pq'
$shimObjs = AddRelObjs $projectRoot @('native/quic/nacl_platform_shims.c') 'sh' 'cc_shim'
$pqObjs  += $shimObjs

$libMbed = NormPath (Join-Path $libDir 'libmbedtls_nacl.a')
$libPtls = NormPath (Join-Path $libDir 'libpicotls_nacl.a')
$libPq   = NormPath (Join-Path $libDir 'libpicoquic_nacl.a')

$lines.Add('')
$lines.Add("build $(NinjaEsc $libMbed): ar_lib " + (($mbedObjs | ForEach-Object { NinjaEsc $_ }) -join ' '))
$lines.Add("build $(NinjaEsc $libPtls): ar_lib " + (($ptlsObjs | ForEach-Object { NinjaEsc $_ }) -join ' '))
$lines.Add("build $(NinjaEsc $libPq): ar_lib "   + (($pqObjs   | ForEach-Object { NinjaEsc $_ }) -join ' '))
$lines.Add('')
$lines.Add("default $(NinjaEsc $libMbed) $(NinjaEsc $libPtls) $(NinjaEsc $libPq)")

$ninjaFile = Join-Path $OutDir 'build.ninja'
[System.IO.File]::WriteAllLines($ninjaFile, $lines, [System.Text.UTF8Encoding]::new($false))
Write-Output "Generated build.ninja ($($mbedSrcs.Count) mbedtls, $($ptlsSrcs.Count) picotls, $($pqRelSrcs.Count + 1) picoquic/shim files)"

& $NinjaExe -C $OutDir -k 10
if ($LASTEXITCODE -ne 0) { throw "ninja failed with exit code $LASTEXITCODE" }
Get-ChildItem $libDir -Filter '*.a' | Select-Object Name, Length | Format-Table -AutoSize
