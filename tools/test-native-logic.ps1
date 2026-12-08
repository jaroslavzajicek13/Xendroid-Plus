# Native Windows host runner (MinGW g++ / clang++) for pure C++20 logic tests
# in emulator-core/src/test/cpp/, avoiding any dependency on WSL.
param(
  [string]$Compiler = $(if ($env:CXX) { $env:CXX } else { "g++" }),
  [string]$BuildDir = ""
)

$ErrorActionPreference = "Stop"
$Root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
if (-not $BuildDir) {
  $BuildDir = Join-Path $Root "build\native-logic-tests-win"
}
New-Item -ItemType Directory -Force -Path $BuildDir | Out-Null

$Cpp = Join-Path $Root "emulator-core\src\main\cpp"
$TestDir = Join-Path $Root "emulator-core\src\test\cpp"
$Stubs = Join-Path $TestDir "stubs"
$Xenia = Join-Path $Cpp "xenia"
$XeniaSrc = Join-Path $Xenia "src"

$CommonFlags = @(
  "-std=c++20", "-O1", "-Wall", "-Wextra",
  "-Wno-unused-parameter", "-Wno-missing-field-initializers", "-Wno-attributes",
  "-mssse3",
  '-D_load_be_u32(p)=__builtin_bswap32(*(const unsigned int*)(p))',
  '-Dposix_memalign(p,a,s)=(((*(p))=_aligned_malloc((s),(a)))==nullptr?12:0)',
  "-I", $Cpp,
  "-I", $Xenia,
  "-I", $XeniaSrc,
  "-I", $Stubs
)

$PureTests = @(
  "presentation_runtime_test",
  "pipeline_cache_file_test",
  "vblank_pacer_test",
  "changed_settings_test",
  "frame_stats_test",
  "audio_buffer_tuner_test",
  "audio_block_renderer_test",
  "xex_header_test",
  "fatx_package_name_test",
  "socket_option_test",
  "xnet_startup_test",
  "structured_jumps_test",
  "draw_export_tracker_test",
  "gpu_compat_perf_test",
  "xam_live_signin_test",
  "jit_frame_start_test"
)

if (Test-Path (Join-Path $TestDir "bench_tools_logic_test.cc")) {
  $PureTests += "bench_tools_logic_test"
}

$Passed = 0
foreach ($Name in $PureTests) {
  $Src = Join-Path $TestDir "$Name.cc"
  if (-not (Test-Path $Src)) { continue }
  $Exe = Join-Path $BuildDir "$Name.exe"
  & $Compiler @CommonFlags $Src -o $Exe
  if ($LASTEXITCODE -ne 0) {
    throw "Compile failed for $Name"
  }
  if ($Name -eq "pipeline_cache_file_test") {
    $Scratch = Join-Path $BuildDir "pipeline-cache-scratch"
    & $Exe $Scratch
  } else {
    & $Exe
  }
  if ($LASTEXITCODE -ne 0) {
    throw "Test failed: $Name"
  }
  $Passed++
}

# string_key_test links utf8.cc
$StringKeyExe = Join-Path $BuildDir "string_key_test.exe"
& $Compiler @CommonFlags (Join-Path $TestDir "string_key_test.cc") (Join-Path $XeniaSrc "xenia\base\utf8.cc") -o $StringKeyExe
if ($LASTEXITCODE -ne 0) { throw "Compile failed for string_key_test" }
& $StringKeyExe
if ($LASTEXITCODE -ne 0) { throw "Test failed: string_key_test" }
$Passed++

# Source-inspection tests (lote16_upstream_test, shader_translation_wait_test, hotfix_032_test, wave1_native_port_opts_test)
$Lote16Exe = Join-Path $BuildDir "lote16_upstream_test.exe"
& $Compiler @CommonFlags (Join-Path $TestDir "lote16_upstream_test.cc") (Join-Path $XeniaSrc "xenia\base\string.cc") (Join-Path $XeniaSrc "xenia\base\utf8.cc") -o $Lote16Exe
if ($LASTEXITCODE -ne 0) { throw "Compile failed for lote16_upstream_test" }
& $Lote16Exe (Join-Path $XeniaSrc "xenia\cpu\backend\a64")
if ($LASTEXITCODE -ne 0) { throw "Test failed: lote16_upstream_test" }
$Passed++

foreach ($Pair in @(
  @("shader_translation_wait_test", (Join-Path $XeniaSrc "xenia")),
  @("hotfix_032_test", $Cpp),
  @("wave1_native_port_opts_test", $Cpp),
  @("wave2_native_port_opts_test", $Cpp),
  @("wave3_jit_hle_logic_test", $Cpp),
  @("wave5_universal_perf_test", $Cpp),
  @("gpu_pipeline_async_test", $Cpp),
  @("gpu_zerocopy_upload_test", $Cpp),
  @("gpu_draw_cuts_test", $Cpp),
  @("wave6_cpu_kernel_edge_test", $Cpp),
  @("audio_adpf_logic_test", $Cpp),
  @("gpu_resolve_opts_test", $Cpp),
  @("gpu_submit_worker_test", $Cpp),
  @("gpu_pm4_ib_cache_test", $Cpp),
  @("wave6_onda4a_rt_quirks_test", $Cpp),
  @("wave6_onda4b_wx_a64_test", $Cpp),
  @("wave7_onda1a_gpu_p0_test", $Cpp),
  @("wave7_onda1b_cpu_wx_test", $Cpp),
  @("wave7_onda2a_cpu_xenios_test", $Cpp),
  @("wave7_onda2b_gpu_spirv_test", $Root),
  @("wave7_onda3a_vk_desc_rings_test", $Cpp),
  @("wave7_onda3b_mem_watch_tex_test", $Cpp),
  @("wave7_onda3c_ram_d24_arch_test", $Root),
  @("wave7_onda3d_content_disc_test", $Root),
  @("wave7_onda3e_pause_guard_test", $Root),
  @("wave7_onda3f_readback_fix_test", $Root),
  @("wave7_onda4a_gpu_mobile_test", $Cpp),
  @("wave7_onda4b_ram_pause_fix_test", $Root),
  @("wave7_onda4c_xsav_jni_contract_test", $Root),
  @("wave7_onda5b_engine_p2_test", $Cpp),
  @("fiber_crash_dladdr_test", $Cpp),
  @("gpu_float24_sample_rate_test", $Cpp),
  @("gpu_spirv_const_oob_test", $Cpp),
  @("gpu_tiling_band_merge_test", $Cpp),
  @("in_pass_resolve_logic_test", $Cpp),
  @("tiling_band_merge_logic_test", $Cpp)
)) {
  $TName = $Pair[0]
  $TArg = $Pair[1]
  $TSrc = Join-Path $TestDir "$TName.cc"
  if (-not (Test-Path $TSrc)) { continue }
  $TExe = Join-Path $BuildDir "$TName.exe"
  & $Compiler @CommonFlags $TSrc -o $TExe
  if ($LASTEXITCODE -ne 0) { throw "Compile failed for $TName" }
  & $TExe $TArg
  if ($LASTEXITCODE -ne 0) { throw "Test failed: $TName" }
  $Passed++
}

# Wave 6 Onda 4C (VK_EXT_present_timing + late-swap + Android 16 Headroom VRS)
$Onda4cSrc = Join-Path $TestDir "wave6_onda4c_platform_test.cc"
if (Test-Path $Onda4cSrc) {
  $Onda4cExe = Join-Path $BuildDir "wave6_onda4c_platform_test.exe"
  $VulkanHeadersInc = Join-Path $Xenia "third_party\Vulkan-Headers\include"
  & $Compiler @CommonFlags "-I" $VulkanHeadersInc "-DXE_DISABLE_ANDROID_DLOPEN=1" $Onda4cSrc -o $Onda4cExe
  if ($LASTEXITCODE -ne 0) { throw "Compile failed for wave6_onda4c_platform_test" }
  & $Onda4cExe $Cpp
  if ($LASTEXITCODE -ne 0) { throw "Test failed: wave6_onda4c_platform_test" }
  $Passed++
}

# Wave 7 Onda 1C (Android 17 BTI linker-ns + VK_EXT_present_timing 6 risks + CVar parity)
$Onda1cSrc = Join-Path $TestDir "wave7_onda1c_platform_present_test.cc"
if (Test-Path $Onda1cSrc) {
  $Onda1cExe = Join-Path $BuildDir "wave7_onda1c_platform_present_test.exe"
  $VulkanHeadersInc = Join-Path $Xenia "third_party\Vulkan-Headers\include"
  & $Compiler @CommonFlags "-I" $VulkanHeadersInc "-DXE_DISABLE_ANDROID_DLOPEN=1" $Onda1cSrc -o $Onda1cExe
  if ($LASTEXITCODE -ne 0) { throw "Compile failed for wave7_onda1c_platform_present_test" }
  & $Onda1cExe $Root
  if ($LASTEXITCODE -ne 0) { throw "Test failed: wave7_onda1c_platform_present_test" }
  $Passed++
}

# Wave 7 Onda 2C (Clean-room present pre-rotation + Adreno detection + Android 15 platform hygiene)
$Onda2cSrc = Join-Path $TestDir "wave7_onda2c_platform_hygiene_test.cc"
if (Test-Path $Onda2cSrc) {
  $Onda2cExe = Join-Path $BuildDir "wave7_onda2c_platform_hygiene_test.exe"
  $VulkanHeadersInc = Join-Path $Xenia "third_party\Vulkan-Headers\include"
  & $Compiler @CommonFlags "-I" $VulkanHeadersInc "-DXE_DISABLE_ANDROID_DLOPEN=1" $Onda2cSrc -o $Onda2cExe
  if ($LASTEXITCODE -ne 0) { throw "Compile failed for wave7_onda2c_platform_hygiene_test" }
  Push-Location $Root
  try {
    & $Onda2cExe
    $Onda2cRc = $LASTEXITCODE
  } finally {
    Pop-Location
  }
  if ($Onda2cRc -ne 0) { throw "Test failed: wave7_onda2c_platform_hygiene_test" }
  $Passed++
}

# RC 0.5.0 root fix: XmaContextNew concurrency/atomics/parser & GuestScheduler XMA fiber fairness (#66/#167/COD).
foreach ($XmaSchedName in @("xma_context_concurrency_test", "guest_scheduler_fairness_xma_test")) {
  $XmaSchedSrc = Join-Path $TestDir "$XmaSchedName.cc"
  if (Test-Path $XmaSchedSrc) {
    $XmaSchedExe = Join-Path $BuildDir "$XmaSchedName.exe"
    & $Compiler @CommonFlags "-pthread" $XmaSchedSrc -o $XmaSchedExe
    if ($LASTEXITCODE -ne 0) { throw "Compile failed for $XmaSchedName" }
    & $XmaSchedExe $Cpp
    if ($LASTEXITCODE -ne 0) { throw "Test failed: $XmaSchedName" }
    $Passed++
  }
}

# v0.5.1 Wave A (BUG-09/10 UMA read-watch & drained priming, BUG-16 ADPF deadline/active TIDs, BUG-20 2-bit SPIR-V non-finite analysis).
$WaveASrc = Join-Path $TestDir "v051_wave_a_logic_test.cc"
if (Test-Path $WaveASrc) {
  $WaveAExe = Join-Path $BuildDir "v051_wave_a_logic_test.exe"
  & $Compiler @CommonFlags "-pthread" $WaveASrc -o $WaveAExe
  if ($LASTEXITCODE -ne 0) { throw "Compile failed for v051_wave_a_logic_test" }
  & $WaveAExe $Root
  if ($LASTEXITCODE -ne 0) { throw "Test failed: v051_wave_a_logic_test" }
  $Passed++
}

# v0.5.1 Wave C CPU/Kernel (BUG-18 direct-ready WakeForSignal/WakeCpu/XEvent::Pulse, BUG-17 HLE fast-paths & A64 inline).
$WaveCSrc = Join-Path $TestDir "v051_wave_c_cpu_test.cc"
if (Test-Path $WaveCSrc) {
  $WaveCExe = Join-Path $BuildDir "v051_wave_c_cpu_test.exe"
  & $Compiler @CommonFlags "-pthread" $WaveCSrc -o $WaveCExe
  if ($LASTEXITCODE -ne 0) { throw "Compile failed for v051_wave_c_cpu_test" }
  & $WaveCExe $Cpp
  if ($LASTEXITCODE -ne 0) { throw "Test failed: v051_wave_c_cpu_test" }
  $Passed++
}

# v0.5.1 Wave C GPU (BUG-19 strict ZPD on-demand lock-free physical read-watch).
$ZpdWatchSrc = Join-Path $TestDir "zpd_strict_watch_logic_test.cc"
if (Test-Path $ZpdWatchSrc) {
  $ZpdWatchExe = Join-Path $BuildDir "zpd_strict_watch_logic_test.exe"
  & $Compiler @CommonFlags "-Werror" "-pthread" $ZpdWatchSrc -o $ZpdWatchExe
  if ($LASTEXITCODE -ne 0) { throw "Compile failed for zpd_strict_watch_logic_test" }
  & $ZpdWatchExe $Cpp
  if ($LASTEXITCODE -ne 0) { throw "Test failed: zpd_strict_watch_logic_test" }
  $Passed++
}

# v0.5.1 Wave D (BUG-14/15 resolve-dest promotion/columns/2D arrays).
$WaveDResolveSrc = Join-Path $TestDir "v051_wave_d_resolve_dest_test.cc"
if (Test-Path $WaveDResolveSrc) {
  $WaveDResolveExe = Join-Path $BuildDir "v051_wave_d_resolve_dest_test.exe"
  & $Compiler @CommonFlags "-Werror" $WaveDResolveSrc -o $WaveDResolveExe
  if ($LASTEXITCODE -ne 0) { throw "Compile failed for v051_wave_d_resolve_dest_test" }
  & $WaveDResolveExe $Cpp
  if ($LASTEXITCODE -ne 0) { throw "Test failed: v051_wave_d_resolve_dest_test" }
  $Passed++
}

# v0.5.1 Wave D (BUG-13 split D24S8 precision probe & aliasing guard).
$WaveDD24Src = Join-Path $TestDir "v051_wave_d_d24s8_probe_test.cc"
if (Test-Path $WaveDD24Src) {
  $WaveDD24Exe = Join-Path $BuildDir "v051_wave_d_d24s8_probe_test.exe"
  & $Compiler @CommonFlags "-Werror" "-pthread" $WaveDD24Src -o $WaveDD24Exe
  if ($LASTEXITCODE -ne 0) { throw "Compile failed for v051_wave_d_d24s8_probe_test" }
  & $WaveDD24Exe $Cpp
  if ($LASTEXITCODE -ne 0) { throw "Test failed: v051_wave_d_d24s8_probe_test" }
  $Passed++
}

# v0.5.1 Wave D (BUG-21 VK_EXT_sample_locations & depth_bias auto-fallback).
$WaveDSlSrc = Join-Path $TestDir "v051_wave_d_sample_locations_test.cc"
if (Test-Path $WaveDSlSrc) {
  $WaveDSlExe = Join-Path $BuildDir "v051_wave_d_sample_locations_test.exe"
  & $Compiler @CommonFlags "-Werror" $WaveDSlSrc -o $WaveDSlExe
  if ($LASTEXITCODE -ne 0) { throw "Compile failed for v051_wave_d_sample_locations_test" }
  & $WaveDSlExe $Cpp
  if ($LASTEXITCODE -ne 0) { throw "Test failed: v051_wave_d_sample_locations_test" }
  $Passed++
}

# v0.5.1 Wave D (BUG-22 DrawReplacesArea multi-RT, depth/stencil aspect split & 4x->2x clear).
$WaveDDrawSrc = Join-Path $TestDir "v051_wave_d_draw_replaces_test.cc"
if (Test-Path $WaveDDrawSrc) {
  $WaveDDrawExe = Join-Path $BuildDir "v051_wave_d_draw_replaces_test.exe"
  & $Compiler @CommonFlags "-Werror" $WaveDDrawSrc -o $WaveDDrawExe
  if ($LASTEXITCODE -ne 0) { throw "Compile failed for v051_wave_d_draw_replaces_test" }
  & $WaveDDrawExe $Cpp
  if ($LASTEXITCODE -ne 0) { throw "Test failed: v051_wave_d_draw_replaces_test" }
  $Passed++
}

# v0.5.1 Wave D (BUG-23 VFS cache partition isolation, LRU quota & 6 GiB guard).
$WaveDVfsSrc = Join-Path $TestDir "v051_wave_d_vfs_cache_test.cc"
if (Test-Path $WaveDVfsSrc) {
  $WaveDVfsExe = Join-Path $BuildDir "v051_wave_d_vfs_cache_test.exe"
  & $Compiler @CommonFlags "-Werror" $WaveDVfsSrc -o $WaveDVfsExe
  if ($LASTEXITCODE -ne 0) { throw "Compile failed for v051_wave_d_vfs_cache_test" }
  & $WaveDVfsExe $Cpp
  if ($LASTEXITCODE -ne 0) { throw "Test failed: v051_wave_d_vfs_cache_test" }
  $Passed++
}

# v0.5.1 Xenolith Lote 1 (A2: SPIR-V translator fixes + kLineLoop IB).
$XenolithA2Src = Join-Path $TestDir "xenolith_spirv_lineloop_test.cc"
if (Test-Path $XenolithA2Src) {
  $XenolithA2Exe = Join-Path $BuildDir "xenolith_spirv_lineloop_test.exe"
  & $Compiler @CommonFlags "-Werror" $XenolithA2Src -o $XenolithA2Exe
  if ($LASTEXITCODE -ne 0) { throw "Compile failed for xenolith_spirv_lineloop_test" }
  & $XenolithA2Exe $Cpp
  if ($LASTEXITCODE -ne 0) { throw "Test failed: xenolith_spirv_lineloop_test" }
  $Passed++
}

# v0.5.1 Xenolith Lote 1 (A6: AAudio DrainWhileDisconnected deadlock fix + stall watchdog).
$XenolithA6Src = Join-Path $TestDir "xenolith_aaudio_watchdog_test.cc"
if (Test-Path $XenolithA6Src) {
  $XenolithA6Exe = Join-Path $BuildDir "xenolith_aaudio_watchdog_test.exe"
  & $Compiler @CommonFlags "-Werror" "-pthread" $XenolithA6Src -o $XenolithA6Exe
  if ($LASTEXITCODE -ne 0) { throw "Compile failed for xenolith_aaudio_watchdog_test" }
  & $XenolithA6Exe $Cpp
  if ($LASTEXITCODE -ne 0) { throw "Test failed: xenolith_aaudio_watchdog_test" }
  $Passed++
}

# v0.5.1 Xenolith Lote 1 (A7/B8/B9/B10/B15: Mali stability, acquire semaphore, held signals, CMake glob, CP Pause).
$XenolithA7Src = Join-Path $TestDir "xenolith_mali_stability_cp_test.cc"
if (Test-Path $XenolithA7Src) {
  $XenolithA7Exe = Join-Path $BuildDir "xenolith_mali_stability_cp_test.exe"
  & $Compiler @CommonFlags "-Werror" "-pthread" $XenolithA7Src -o $XenolithA7Exe
  if ($LASTEXITCODE -ne 0) { throw "Compile failed for xenolith_mali_stability_cp_test" }
  & $XenolithA7Exe $Cpp
  if ($LASTEXITCODE -ne 0) { throw "Test failed: xenolith_mali_stability_cp_test" }
  $Passed++
}

# v0.5.1 Xenolith Lote 1 (A1/A9/B14/B16/B17: Qualcomm zero-copy guard, submission budget, resolution scale, host_condition quirks, probe).
$XenolithA1Src = Join-Path $TestDir "xenolith_gpu_quirks_budget_test.cc"
if (Test-Path $XenolithA1Src) {
  $XenolithA1Exe = Join-Path $BuildDir "xenolith_gpu_quirks_budget_test.exe"
  & $Compiler @CommonFlags "-Werror" "-pthread" $XenolithA1Src -o $XenolithA1Exe
  if ($LASTEXITCODE -ne 0) { throw "Compile failed for xenolith_gpu_quirks_budget_test" }
  & $XenolithA1Exe $Cpp
  if ($LASTEXITCODE -ne 0) { throw "Test failed: xenolith_gpu_quirks_budget_test" }
  $Passed++
}

# v0.5.1 Xenolith Lote 1 (A8: bit_range::AnySetInRange, arm64_simd CopyAndSwap/scanners, Guard D3/D4).
$XenolithA8Src = Join-Path $TestDir "xenolith_simd_bitrange_test.cc"
if (Test-Path $XenolithA8Src) {
  $XenolithA8Exe = Join-Path $BuildDir "xenolith_simd_bitrange_test.exe"
  & $Compiler @CommonFlags "-Werror" $XenolithA8Src -o $XenolithA8Exe
  if ($LASTEXITCODE -ne 0) { throw "Compile failed for xenolith_simd_bitrange_test" }
  & $XenolithA8Exe $Cpp
  if ($LASTEXITCODE -ne 0) { throw "Test failed: xenolith_simd_bitrange_test" }
  $Passed++
}

# v0.5.1 Xenolith Lote 2 (A8 LDAPR, A3 [membase, wN, uxtw]+FP swap, A4 cross-block FPCR + TryEmitInlineHleSync guard).
$XenolithA4Src = Join-Path $TestDir "xenolith_a64_fpcr_codegen_test.cc"
if (Test-Path $XenolithA4Src) {
  $XenolithA4Exe = Join-Path $BuildDir "xenolith_a64_fpcr_codegen_test.exe"
  & $Compiler @CommonFlags "-Werror" "-pthread" $XenolithA4Src -o $XenolithA4Exe
  if ($LASTEXITCODE -ne 0) { throw "Compile failed for xenolith_a64_fpcr_codegen_test" }
  & $XenolithA4Exe $Cpp
  if ($LASTEXITCODE -ne 0) { throw "Test failed: xenolith_a64_fpcr_codegen_test" }
  $Passed++
}

# v0.5.1 Xenolith Lote 2 (B1 vexptefp/vlogefp leaf helpers, B2 vmrghb/lb, B3 LoadV128Const, B5 A64/PPC opts & Guard D4).
$XenolithB1Src = Join-Path $TestDir "xenolith_a64_b1_b5_test.cc"
if (Test-Path $XenolithB1Src) {
  $XenolithB1Exe = Join-Path $BuildDir "xenolith_a64_b1_b5_test.exe"
  & $Compiler @CommonFlags "-Werror" "-pthread" $XenolithB1Src -o $XenolithB1Exe
  if ($LASTEXITCODE -ne 0) { throw "Compile failed for xenolith_a64_b1_b5_test" }
  & $XenolithB1Exe $Cpp
  if ($LASTEXITCODE -ne 0) { throw "Test failed: xenolith_a64_b1_b5_test" }
  $Passed++
}

# v0.5.1 Xenolith Lote 2 (B4 Mbed TLS ARMv8 crypto + RtlComputeCrc32 HW + Guards D3/D6).
$XenolithB4Src = Join-Path $TestDir "xenolith_crypto_crc32_test.cc"
if (Test-Path $XenolithB4Src) {
  $MbedDir = Join-Path $Xenia "third_party\mbedtls"
  $MbedXeniaDir = Join-Path $Xenia "third_party\mbedtls-xenia"
  $MbedInc = Join-Path $MbedDir "include"
  $MbedLib = Join-Path $MbedDir "library"
  $MbedCfgDef = '-DMBEDTLS_CONFIG_FILE=\"xenia_mbedtls_config.h\"'
  $MbedCFiles = @(
    (Join-Path $MbedLib "aes.c"),
    (Join-Path $MbedLib "aesce.c"),
    (Join-Path $MbedLib "sha1.c"),
    (Join-Path $MbedLib "sha256.c"),
    (Join-Path $MbedLib "platform_util.c"),
    (Join-Path $MbedXeniaDir "sha1_armv8.c")
  )
  $MbedObjs = @()
  foreach ($CFile in $MbedCFiles) {
    $Obj = Join-Path $BuildDir ("mbedtls_" + [System.IO.Path]::GetFileNameWithoutExtension($CFile) + ".o")
    & $Compiler -x c -std=c17 -O1 -Wall -Wextra -Wno-unused-parameter -DMBEDTLS_PLATFORM_C -I $MbedInc -I $MbedXeniaDir $MbedCfgDef -c $CFile -o $Obj
    if ($LASTEXITCODE -ne 0) { throw "Compile failed for $CFile" }
    $MbedObjs += $Obj
  }
  $XenolithB4Exe = Join-Path $BuildDir "xenolith_crypto_crc32_test.exe"
  & $Compiler @CommonFlags "-Werror" "-pthread" "-DMBEDTLS_PLATFORM_C" "-I" $MbedInc "-I" $MbedXeniaDir $MbedCfgDef $XenolithB4Src @MbedObjs -o $XenolithB4Exe
  if ($LASTEXITCODE -ne 0) { throw "Compile failed for xenolith_crypto_crc32_test" }
  & $XenolithB4Exe $Cpp
  if ($LASTEXITCODE -ne 0) { throw "Test failed: xenolith_crypto_crc32_test" }
  $Passed++
}

# v0.5.1 Xenolith Lote 2 (A5 VFS cache0/cache1 + Guards D5/D7, B6 XTimer ABBA, B7 Relaunch, B11 STFS save_xuid).
$XenolithA5Src = Join-Path $TestDir "xenolith_vfs_xtimer_relaunch_test.cc"
if (Test-Path $XenolithA5Src) {
  $XenolithA5Exe = Join-Path $BuildDir "xenolith_vfs_xtimer_relaunch_test.exe"
  & $Compiler @CommonFlags "-Werror" "-pthread" $XenolithA5Src -o $XenolithA5Exe
  if ($LASTEXITCODE -ne 0) { throw "Compile failed for xenolith_vfs_xtimer_relaunch_test" }
  & $XenolithA5Exe $Cpp
  if ($LASTEXITCODE -ne 0) { throw "Test failed: xenolith_vfs_xtimer_relaunch_test" }
  $Passed++
}

# XSAV v2/v3 logic & adversarial tests (links lz4.c + byte_stream.cc + xxhash header-only)
foreach ($XsavName in @("xsav_v2_logic_test", "xsav_v2_adversarial_test")) {
  $XsavSrc = Join-Path $TestDir "$XsavName.cc"
  if (Test-Path $XsavSrc) {
    $XsavExe = Join-Path $BuildDir "$XsavName.exe"
    & $Compiler @CommonFlags "-pthread" `
      $XsavSrc `
      (Join-Path $XeniaSrc "xenia\base\byte_stream.cc") `
      (Join-Path $Xenia "third_party\lz4\lz4.c") `
      -o $XsavExe
    if ($LASTEXITCODE -ne 0) { throw "Compile failed for $XsavName" }
    & $XsavExe $Cpp
    if ($LASTEXITCODE -ne 0) { throw "Test failed: $XsavName" }
    $Passed++
  }
}

# RC 0.5.1 #187: fiber TLS pin across RunBlockingIo/BlockCurrentThread & xe_global_mutex multi-thread stress.
$FiberTlsSrc = Join-Path $TestDir "fiber_tls_migration_test.cc"
if (Test-Path $FiberTlsSrc) {
  $FiberTlsExe = Join-Path $BuildDir "fiber_tls_migration_test.exe"
  & $Compiler @CommonFlags "-Wno-unused-function" "-Wno-sign-compare" "-Werror" "-pthread" $FiberTlsSrc (Join-Path $XeniaSrc "xenia\base\mutex.cc") -o $FiberTlsExe
  if ($LASTEXITCODE -ne 0) { throw "Compile failed for fiber_tls_migration_test" }
  & $FiberTlsExe $Cpp
  if ($LASTEXITCODE -ne 0) { throw "Test failed: fiber_tls_migration_test" }
  $Passed++
}

Write-Output "test-native-logic.ps1: PASS ($Passed suite(s) passed on Windows host via $Compiler)"
