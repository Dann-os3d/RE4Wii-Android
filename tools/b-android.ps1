# Android build (arm64-v8a): configure | build | stage | stage10.
# Renderer WebGPU 1.0 (libmain10.so): a second tree built from aurora10/, e.g.
#   -Mode configure -BuildDir generated\build\android10 -Extra '-DMKW_AURORA_DIR=<root>/aurora10'
#   -Mode build -BuildDir generated\build\android10, then -Mode stage10 -BuildDir generated\build\android10
# (after the normal stage).
param(
    [ValidateSet('configure', 'build', 'stage', 'stage10')][string]$Mode = 'build',
    [int]$Jobs = 12,
    [int]$TranslatedJobs = 6,
    [string]$Ndk = (Join-Path $env:LOCALAPPDATA 'Android\Sdk\ndk\28.2.13676358'),
    # Another build tree (b-pgo.ps1 keeps the instrumented build apart) and extra -D options.
    [string]$BuildDir = 'generated\build\android',
    [string[]]$Extra = @()
)
$ErrorActionPreference = 'Stop'
$root = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$ws = $root
$tp = Join-Path $root 'third_party'
$bd = Join-Path $root $BuildDir
$logs = Join-Path $root 'generated\logs'
$cmake = Join-Path $tp 'cmake\bin\cmake.exe'
$ninja = Join-Path $tp 'ninja\ninja.exe'
$deps = Join-Path $tp 'deps'
function P([string]$p) { [IO.Path]::GetFullPath($p).Replace('\', '/') }
$env:PATH = "$(Split-Path $cmake);$(Split-Path $ninja);$env:SystemRoot\System32;$env:SystemRoot"

if ($Mode -eq 'configure') {
    if (-not (Test-Path (Join-Path $Ndk 'build\cmake\android.toolchain.cmake'))) { throw "NDK not found: $Ndk" }
    $a = @('-S', (P (Join-Path $ws 'runtime')), '-B', (P $bd), '-G', 'Ninja', "-DCMAKE_MAKE_PROGRAM=$(P $ninja)",
        "-DCMAKE_TOOLCHAIN_FILE=$(P (Join-Path $Ndk 'build\cmake\android.toolchain.cmake'))",
        '-DANDROID_ABI=arm64-v8a', '-DANDROID_PLATFORM=android-30', '-DANDROID_STL=c++_static',
        '-DCMAKE_BUILD_TYPE=Release', '-DAURORA_DAWN_PROVIDER=package', '-DAURORA_SDL3_PROVIDER=vendor',
        '-DCMAKE_POLICY_DEFAULT_CMP0168=NEW', '-DFETCHCONTENT_FULLY_DISCONNECTED=ON',
        "-DMKW_TRANSLATED_COMPILE_JOBS=$TranslatedJobs") + $Extra
    foreach ($d in Get-ChildItem -LiteralPath $deps -Directory) {
        if ($d.Name -eq 'mbedtls') { $a += "-DFETCHCONTENT_SOURCE_DIR_MKW_MBEDTLS_UPSTREAM=$(P $d.FullName)"; continue }
        if ($d.Name -in @('native_prebuilt', 'cppwinrt', 'dawn_prebuilt', 'dawn_prebuilt_android')) { continue }
        $a += "-DFETCHCONTENT_SOURCE_DIR_$($d.Name.ToUpperInvariant())=$(P $d.FullName)"
    }
    $a += "-DFETCHCONTENT_SOURCE_DIR_DAWN_PREBUILT=$(P (Join-Path $deps 'dawn_prebuilt_android'))"
    $ErrorActionPreference = 'Continue'
    & $cmake @a 2>&1 | ForEach-Object { "$_" } | Out-File (Join-Path $logs 'configure.log') -Encoding utf8
    "configure exit $LASTEXITCODE"; exit $LASTEXITCODE
}
if ($Mode -eq 'build') {
    $ErrorActionPreference = 'Continue'
    # Full output goes to build.log. The console shows one progress line, redrawn in place (bar,
    # percent, ninja's done/total, elapsed time, an estimate of the time left, the current step),
    # and every error line at once.
    # The log is opened shared (an editor or a build still exiting may hold it); if it is locked, the
    # run writes build-<time>.log instead.
    $logPath = Join-Path $logs 'build.log'
    try { $fs = New-Object IO.FileStream($logPath, [IO.FileMode]::Create, [IO.FileAccess]::Write, [IO.FileShare]::ReadWrite) }
    catch {
        $logPath = Join-Path $logs ('build-{0:yyyyMMdd-HHmmss}.log' -f (Get-Date))
        $fs = New-Object IO.FileStream($logPath, [IO.FileMode]::Create, [IO.FileAccess]::Write, [IO.FileShare]::ReadWrite)
    }
    $log = New-Object IO.StreamWriter($fs, (New-Object Text.UTF8Encoding($true)))
    $logShown = 'generated/logs/' + (Split-Path $logPath -Leaf)
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $E = [char]27
    $c = @{ Bar = "$E[38;5;39m"; Rest = "$E[38;5;238m"; Pct = "$E[1;97m"; Dim = "$E[38;5;245m"; Ok = "$E[38;5;78m";
            Bad = "$E[38;5;203m"; Off = "$E[0m" }
    $oldEncoding = [Console]::OutputEncoding
    [Console]::OutputEncoding = New-Object Text.UTF8Encoding($false)
    $state = @{ Errors = 0; Drawn = $false; Steps = 0 }
    function Format-Span([double]$s) {
        $t = [TimeSpan]::FromSeconds([math]::Max(0, $s))
        if ($t.TotalHours -ge 1) { '{0}:{1:00}:{2:00}' -f [int][math]::Floor($t.TotalHours), $t.Minutes, $t.Seconds }
        else { '{0:00}:{1:00}' -f $t.Minutes, $t.Seconds }
    }
    function Clear-Line { [Console]::Write("`r$E[2K") }
    function Get-Width { try { [Console]::WindowWidth } catch { 120 } }
    [Console]::Write("$E[?25l")
    try {
        & $cmake --build $bd --target WiiCompiled --parallel $Jobs -- -k 0 2>&1 | ForEach-Object {
            $line = "$_"
            $log.WriteLine($line)
            if ($line -match '^\[(\d+)/(\d+)\]\s*(.*)$') {
                $done = [int]$Matches[1]; $total = [int]$Matches[2]; $state.Steps = $total
                $frac = if ($total -gt 0) { [math]::Min(1.0, [double]$done / $total) } else { 0.0 }
                $el = $sw.Elapsed.TotalSeconds
                $left = if ($done -ge 3 -and $el -ge 5) { '~' + (Format-Span ($el * ($total - $done) / $done)) + ' left' } else { 'estimating' }
                $width = 28
                $fill = [int][math]::Floor($width * $frac)
                $bar = "$($c.Bar)$([string][char]0x2588 * $fill)$($c.Rest)$([string][char]0x2591 * ($width - $fill))$($c.Off)"
                $info = '{0,3}%' -f [int][math]::Floor(100 * $frac)
                $meta = "$done/$total  $([char]0x00B7)  $(Format-Span $el)  $([char]0x00B7)  $left"
                $what = Split-Path (($Matches[3] -replace '^(Building \S+ object|Linking \S+( \S+)? (library|executable)?)\s*', '')) -Leaf
                $room = (Get-Width) - 1 - (2 + $width + 2 + $info.Length + 2 + $meta.Length + 2)
                $tail = if ($room -gt 8) { if ($what.Length -gt $room) { '...' + $what.Substring($what.Length - $room + 3) } else { $what } } else { '' }
                Clear-Line
                [Console]::Write("  $bar  $($c.Pct)$info$($c.Off)  $($c.Dim)$meta$($c.Off)  $($c.Rest)$tail$($c.Off)")
                $state.Drawn = $true
            } elseif ($line -match '^FAILED:|\berror\b|: fatal ') {
                $state.Errors++
                if ($state.Drawn) { Clear-Line; $state.Drawn = $false }
                [Console]::WriteLine("  $($c.Bad)$line$($c.Off)")
            }
        }
            $code = $LASTEXITCODE
    } finally {
        if ($log) { $log.Dispose() }
        if ($state.Drawn) { Clear-Line }
        [Console]::Write("$E[?25h")
    }
    $time = Format-Span $sw.Elapsed.TotalSeconds
    if ($code -eq 0) {
        [Console]::WriteLine("  $($c.Ok)$([char]0x2714) Android build done$($c.Off)  $($c.Dim)$time  $([char]0x00B7)  $($state.Steps) steps$($c.Off)")
    } else {
        [Console]::WriteLine("  $($c.Bad)$([char]0x2716) Android build failed (exit $code)$($c.Off)  $($c.Dim)$time  $([char]0x00B7)  $($state.Errors) error lines  $([char]0x00B7)  $logShown$($c.Off)")
    }
    [Console]::OutputEncoding = $oldEncoding
    "build exit $code"
    exit $code
}
if ($Mode -eq 'stage10') {
    $strip = Join-Path $Ndk 'toolchains\llvm\prebuilt\windows-x86_64\bin\llvm-strip.exe'
    $libDir = Join-Path $root 'generated\build\android-native\jniLibs\arm64-v8a'
    & $strip --strip-unneeded -o (Join-Path $libDir 'libmain10.so') (Join-Path $bd 'libmain.so')
    Get-Item (Join-Path $libDir 'libmain10.so') | ForEach-Object { '{0:N1} MB {1}' -f ($_.Length / 1MB), $_.FullName }
    exit 0
}
if ($Mode -eq 'stage') {
    $strip = Join-Path $Ndk 'toolchains\llvm\prebuilt\windows-x86_64\bin\llvm-strip.exe'
    $native = Join-Path $root 'generated\build\android-native'
    $libDir = Join-Path $native 'jniLibs\arm64-v8a'
    New-Item -ItemType Directory -Force $libDir | Out-Null
    # libmain.so ships zstd-packed in assets (the app's NativeLib unpacks it once per install):
    # about 48 MB in the APK instead of 113 MB deflated as a jniLib.
    $stripped = Join-Path $native 'libmain.so'
    & $strip --strip-unneeded -o $stripped (Join-Path $bd 'libmain.so')
    $old = Join-Path $libDir 'libmain.so'
    if (Test-Path $old) { Remove-Item $old -Force }
    $hookNames = 'libhook_impl.so', 'libmain_hook.so', 'libfile_redirect_hook.so', 'libgsl_alloc_hook.so'
    Get-ChildItem $bd -Recurse -Filter '*.so' | Where-Object { $_.Name -ne 'libmain.so' -and $hookNames -notcontains $_.Name } |
        ForEach-Object { & $strip --strip-unneeded -o (Join-Path $libDir $_.Name) $_.FullName; "bundled $($_.Name)" }
    $assets = Join-Path $native 'assets\runtime'
    if (Test-Path $assets) { Remove-Item $assets -Recurse -Force }
    New-Item -ItemType Directory -Force $assets | Out-Null
    foreach ($f in 'dsp_coef.bin', 'cacert.pem') {
        $src = Join-Path $bd $f
        if (Test-Path $src) { Copy-Item $src $assets } else { "missing: $f" }
    }
    # Pipeline seed (aurora merges it into the player's pipeline cache at start), made from testers'
    # Share Shader Cache zips with generated/cache/shader-seed/merge_seed.py.
    $seed = Join-Path $root 'generated\cache\shader-seed\initial_pipeline_cache.db'
    if (Test-Path $seed) { Copy-Item $seed $assets; 'seed {0:N1} MB' -f ((Get-Item $seed).Length / 1MB) } else { 'no pipeline seed' }
    # libadrenotools hooks: loaded from a folder at run time, so they ship as assets (the app copies
    # runtime/ out of the APK) instead of jniLibs, which are not extracted.
    $hookOut = Join-Path $assets 'gpu_hooks'
    New-Item -ItemType Directory -Force $hookOut | Out-Null
    foreach ($h in $hookNames) {
        $src = Get-ChildItem $bd -Recurse -Filter $h | Select-Object -First 1
        if ($src) { & $strip --strip-unneeded -o (Join-Path $hookOut $h) $src.FullName; "hook $h" } else { "missing hook: $h" }
    }
    if (Test-Path (Join-Path $bd 'wii_bootstrap')) { Copy-Item (Join-Path $bd 'wii_bootstrap') $assets -Recurse }
    $packDir = Join-Path $native 'assets\native'
    New-Item -ItemType Directory -Force $packDir | Out-Null
    $py = (Get-Command python -ErrorAction SilentlyContinue).Source
    if (-not $py) { $py = Get-ChildItem (Join-Path $env:LOCALAPPDATA 'Programs\Python\Python31*\python.exe') |
        Sort-Object FullName -Descending | Select-Object -First 1 -ExpandProperty FullName }
    & $py -I (Join-Path $root 'tools\pack-zst.py') $stripped (Join-Path $packDir 'libmain.so.zst')
    if ($LASTEXITCODE -ne 0) { throw 'packing libmain.so failed (needs Python 3.14+)' }
}
