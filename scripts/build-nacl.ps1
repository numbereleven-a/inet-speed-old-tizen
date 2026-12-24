param(
    [Parameter(Mandatory = $true)][string]$PepperDir,
    [Parameter(Mandatory = $true)][string]$MbedTlsDir,
    [Parameter(Mandatory = $true)][string]$PicotlsDir,
    [Parameter(Mandatory = $true)][string]$PicoquicDir,
    [string]$LibDir = '',
    [string]$OutNexe = ''
)
$ErrorActionPreference = 'Stop'

$projectRoot = Split-Path -Parent $PSScriptRoot
if (-not $LibDir) { $LibDir = Join-Path $projectRoot 'build\arm-nacl\lib' }
if (-not $OutNexe) { $OutNexe = Join-Path $projectRoot 'app\nacl\quic_client_arm.nexe' }
$objDir = Join-Path $projectRoot 'build\arm-nacl\obj'
New-Item -ItemType Directory -Force -Path $objDir, (Split-Path -Parent $OutNexe) | Out-Null

$gcc   = Join-Path $PepperDir 'toolchain\win_arm_newlib\bin\arm-nacl-gcc.exe'
$strip = Join-Path $PepperDir 'toolchain\win_arm_newlib\bin\arm-nacl-strip.exe'
$pepperInc = Join-Path $PepperDir 'include'
$newlibInc = Join-Path $PepperDir 'include\newlib'

$libMbed = Join-Path $LibDir 'libmbedtls_nacl.a'
$libPtls = Join-Path $LibDir 'libpicotls_nacl.a'
$libPq   = Join-Path $LibDir 'libpicoquic_nacl.a'
foreach ($f in @($gcc, $strip, $libMbed, $libPtls, $libPq)) {
    if (-not (Test-Path -LiteralPath $f)) { throw "Required file not found: $f" }
}

$obj = Join-Path $objDir 'quic_client_nacl.o'
Push-Location $projectRoot
try {
    # Compile with relative path from project root and -O2 -w (avoids GCC 4.9.2 ICE and absolute __FILE__ paths)
    & $gcc -std=gnu11 -include pthread.h -O2 -w -DNDEBUG -fno-strict-aliasing `
        -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L `
        '-DMBEDTLS_USER_CONFIG_FILE=\"mbedtls_nacl_config.h\"' `
        -DPICOQUIC_WITH_MBEDTLS -DPTLS_WITHOUT_OPENSSL -DPTLS_WITHOUT_FUSION -DDISABLE_DEBUG_PRINTF `
        -I 'native/quic' -I 'native/quic/compat_inc' `
        -I $pepperInc -I $newlibInc `
        -I (Join-Path $PicoquicDir 'picoquic') `
        -I (Join-Path $PicoquicDir 'picoquic_mbedtls') `
        -I (Join-Path $PicoquicDir 'picohttp') `
        -I (Join-Path $PicotlsDir 'include') `
        -I (Join-Path $MbedTlsDir 'include') `
        -c 'native/quic/quic_client_nacl.c' -o $obj
    if ($LASTEXITCODE -ne 0) { throw "Failed to compile quic_client_nacl.c ($LASTEXITCODE)" }

    & $gcc -O2 $obj $libPq $libPtls $libMbed $libPq -o $OutNexe -lppapi -lpthread -lm
    if ($LASTEXITCODE -ne 0) { throw "Failed to link $OutNexe ($LASTEXITCODE)" }

    & $strip $OutNexe
    if ($LASTEXITCODE -ne 0) { throw "Failed to strip $OutNexe ($LASTEXITCODE)" }

    # Verify no absolute host paths leaked into the stripped binary
    $raw = [System.Text.Encoding]::ASCII.GetString([System.IO.File]::ReadAllBytes($OutNexe))
    $leaks = [regex]::Matches($raw, '[A-Za-z]:[/\\](?:Users|Temp|Projects|Work|Tools|Program Files|tizen-studio)[/\\]|[/](?:Users|home)[/]', [System.Text.RegularExpressions.RegexOptions]::IgnoreCase)
    if ($leaks.Count -gt 0) {
        $samples = ($leaks | Select-Object -First 5 | ForEach-Object { $_.Value }) -join ', '
        throw "Absolute host path strings found in compiled nexe: $samples"
    }

    $info = Get-Item -LiteralPath $OutNexe
    Write-Output "Built $($info.Name) ($($info.Length) bytes, 0 host path leaks)"
} finally {
    Pop-Location
}
