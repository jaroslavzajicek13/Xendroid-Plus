#!/usr/bin/env bash
# Pure-logic native tests (no Vulkan): presentation policy, frame-generation
# schedule, the pipeline cache file store, the guest vblank pacer, the native crash
# record (written from a real fault handler), the changed-settings lines, the guest
# frame stats, the adaptive audio buffer, the audio drivers' block processing,
# the XEX header and title update patch bounds, the names installed content
# packages take, the socket option values, the XNet startup parameters, the shader
# jumps translated as if and else, the barriers between exporting draws, and the
# software RTZ ALU / EDRAM alias / centroid clamp helpers.
# They need only a C++20 compiler.
# With XENDROID_NDK, also host threads: APCs alerted at once to several threads,
# and waits given the same handle twice.
#
# Compiler: $CXX (default c++). On a host without one (no libstdc++/glibc headers,
# as in a bare WSL), set XENDROID_NDK to an NDK root: the tests are then built as
# static x86_64 Android executables, which a Linux kernel runs directly.
set -euo pipefail
root="$(realpath "$(dirname "${BASH_SOURCE[0]}")/..")"
build="${XENDROID_HOST_TEST_BUILD:-$root/build/native-logic-tests}"
mkdir -p "$build"
cpp="$root/emulator-core/src/main/cpp"
test="$root/emulator-core/src/test/cpp"
if [[ -n "${XENDROID_NDK:-}" ]]; then
    cxx=("$XENDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/x86_64-linux-android29-clang++" -static)
    export TMPDIR="${TMPDIR:-/tmp}"
    dl=()
else
    cxx=("${CXX:-c++}")
    dl=(-ldl)   # dladdr/dl_iterate_phdr before glibc 2.34
fi
# SSSE3 is not part of the x86-64 baseline, and conversion.h uses
# _mm_shuffle_epi8 for the 5.1 -> 2.0 downmix.
arch=()
if [[ "$(uname -m)" == "x86_64" ]]; then
    arch=(-mssse3)
fi
flags=(-std=c++20 -O1 -Wall "${arch[@]}" -I "$cpp" -I "$cpp/xenia" -I "$cpp/xenia/src" -I "$test/stubs")
for name in presentation_runtime_test pipeline_cache_file_test vblank_pacer_test changed_settings_test frame_stats_test audio_buffer_tuner_test audio_block_renderer_test xex_header_test fatx_package_name_test socket_option_test xnet_startup_test structured_jumps_test draw_export_tracker_test gpu_compat_perf_test xam_live_signin_test jit_frame_start_test bench_tools_logic_test; do
    "${cxx[@]}" "${flags[@]}" "$test/$name.cc" -o "$build/$name"
done
# C01: the crash record is a source file of its own (signal-handler code).
"${cxx[@]}" "${flags[@]}" "$test/crash_record_test.cc" "$cpp/xe_crash_record.cpp" -o "$build/crash_record_test" "${dl[@]}"
"${cxx[@]}" "${flags[@]}" "$test/string_key_test.cc" "$cpp/xenia/src/xenia/base/utf8.cc" -o "$build/string_key_test"
"$build/presentation_runtime_test"
"$build/pipeline_cache_file_test" "$build/pipeline-cache-scratch"
"$build/vblank_pacer_test"
"$build/changed_settings_test"
"$build/frame_stats_test"
"$build/audio_buffer_tuner_test"
"$build/audio_block_renderer_test"
"$build/xex_header_test"
"$build/fatx_package_name_test"
"$build/socket_option_test"
"$build/xnet_startup_test"
"$build/structured_jumps_test"
"$build/draw_export_tracker_test"
"$build/gpu_compat_perf_test"
"$build/xam_live_signin_test"
"$build/jit_frame_start_test"
"$build/bench_tools_logic_test"
"$build/crash_record_test" "$build/crash-record-scratch"
"$build/string_key_test"
"${cxx[@]}" "${flags[@]}" "$test/lote16_upstream_test.cc" \
    "$cpp/xenia/src/xenia/base/string.cc" \
    "$cpp/xenia/src/xenia/base/utf8.cc" -o "$build/lote16_upstream_test"
"$build/lote16_upstream_test" "$cpp/xenia/src/xenia/cpu/backend/a64"
"${cxx[@]}" "${flags[@]}" -pthread "$test/shader_translation_wait_test.cc" -o "$build/shader_translation_wait_test"
"$build/shader_translation_wait_test" "$cpp/xenia/src/xenia"
"${cxx[@]}" "${flags[@]}" -pthread "$test/hotfix_032_test.cc" -o "$build/hotfix_032_test"
"$build/hotfix_032_test" "$cpp"
"${cxx[@]}" "${flags[@]}" "$test/wave1_native_port_opts_test.cc" -o "$build/wave1_native_port_opts_test"
"$build/wave1_native_port_opts_test" "$cpp"
"${cxx[@]}" "${flags[@]}" "$test/wave2_native_port_opts_test.cc" -o "$build/wave2_native_port_opts_test"
"$build/wave2_native_port_opts_test" "$cpp"
"${cxx[@]}" "${flags[@]}" -DXE_DISABLE_ANDROID_DLOPEN=1 "$test/wave3_jit_hle_logic_test.cc" -o "$build/wave3_jit_hle_logic_test"
"$build/wave3_jit_hle_logic_test" "$cpp"
"${cxx[@]}" "${flags[@]}" -DXE_DISABLE_ANDROID_DLOPEN=1 "$test/wave4_crossblock_jprof_logic_test.cc" -o "$build/wave4_crossblock_jprof_logic_test"
"$build/wave4_crossblock_jprof_logic_test" "$cpp" "$build/wave4-scratch"
"${cxx[@]}" "${flags[@]}" "$test/wave5_universal_perf_test.cc" -o "$build/wave5_universal_perf_test"
"$build/wave5_universal_perf_test" "$cpp"
"${cxx[@]}" "${flags[@]}" -pthread "$test/gpu_pipeline_async_test.cc" -o "$build/gpu_pipeline_async_test"
"$build/gpu_pipeline_async_test" "$cpp"
"${cxx[@]}" "${flags[@]}" -pthread "$test/gpu_zerocopy_upload_test.cc" -o "$build/gpu_zerocopy_upload_test"
"$build/gpu_zerocopy_upload_test" "$cpp"
"${cxx[@]}" "${flags[@]}" -pthread "$test/gpu_draw_cuts_test.cc" -o "$build/gpu_draw_cuts_test"
"$build/gpu_draw_cuts_test" "$cpp"
"${cxx[@]}" "${flags[@]}" "$test/wave6_cpu_kernel_edge_test.cc" -o "$build/wave6_cpu_kernel_edge_test"
"$build/wave6_cpu_kernel_edge_test" "$cpp"
"${cxx[@]}" "${flags[@]}" -DXE_DISABLE_ANDROID_DLOPEN=1 "$test/audio_adpf_logic_test.cc" -o "$build/audio_adpf_logic_test"
"$build/audio_adpf_logic_test" "$cpp"
"${cxx[@]}" "${flags[@]}" "$test/gpu_resolve_opts_test.cc" -o "$build/gpu_resolve_opts_test"
"$build/gpu_resolve_opts_test" "$cpp"
"${cxx[@]}" "${flags[@]}" -pthread "$test/gpu_submit_worker_test.cc" -o "$build/gpu_submit_worker_test"
"$build/gpu_submit_worker_test" "$cpp"
"${cxx[@]}" "${flags[@]}" -pthread "$test/gpu_pm4_ib_cache_test.cc" -o "$build/gpu_pm4_ib_cache_test"
"$build/gpu_pm4_ib_cache_test" "$cpp"
"${cxx[@]}" "${flags[@]}" "$test/wave6_onda4a_rt_quirks_test.cc" -o "$build/wave6_onda4a_rt_quirks_test"
"$build/wave6_onda4a_rt_quirks_test" "$cpp"
"${cxx[@]}" "${flags[@]}" "$test/wave6_onda4b_wx_a64_test.cc" -o "$build/wave6_onda4b_wx_a64_test"
"$build/wave6_onda4b_wx_a64_test" "$cpp"
"${cxx[@]}" "${flags[@]}" -I "$cpp/xenia/third_party/Vulkan-Headers/include" -DXE_DISABLE_ANDROID_DLOPEN=1 "$test/wave6_onda4c_platform_test.cc" -o "$build/wave6_onda4c_platform_test"
"$build/wave6_onda4c_platform_test" "$cpp"
# Wave 7 Onda 1 (1A GPU P0 hardening, 1B CPU/W^X/POSIX P0, 1C platform/present_timing P0).
"${cxx[@]}" "${flags[@]}" -pthread "$test/wave7_onda1a_gpu_p0_test.cc" -o "$build/wave7_onda1a_gpu_p0_test"
"$build/wave7_onda1a_gpu_p0_test" "$cpp"
"${cxx[@]}" "${flags[@]}" -pthread "$test/wave7_onda1b_cpu_wx_test.cc" -o "$build/wave7_onda1b_cpu_wx_test"
"$build/wave7_onda1b_cpu_wx_test" "$cpp"
"${cxx[@]}" "${flags[@]}" -I "$cpp/xenia/third_party/Vulkan-Headers/include" -DXE_DISABLE_ANDROID_DLOPEN=1 "$test/wave7_onda1c_platform_present_test.cc" -o "$build/wave7_onda1c_platform_present_test"
"$build/wave7_onda1c_platform_present_test" "$root"
# Wave 7 Onda 2 (2A CPU/XeniOS/clock/watchdog, 2B GPU/SPIR-V/TBDR/memexport, 2C platform hygiene/pre-rotation).
"${cxx[@]}" "${flags[@]}" -Wno-attributes -pthread "$test/wave7_onda2a_cpu_xenios_test.cc" -o "$build/wave7_onda2a_cpu_xenios_test"
"$build/wave7_onda2a_cpu_xenios_test" "$cpp"
"${cxx[@]}" "${flags[@]}" -Wno-attributes -pthread "$test/wave7_onda2b_gpu_spirv_test.cc" -o "$build/wave7_onda2b_gpu_spirv_test"
"$build/wave7_onda2b_gpu_spirv_test" "$root"
"${cxx[@]}" "${flags[@]}" -Wno-attributes -pthread -I "$cpp/xenia/third_party/Vulkan-Headers/include" -DXE_DISABLE_ANDROID_DLOPEN=1 "$test/wave7_onda2c_platform_hygiene_test.cc" -o "$build/wave7_onda2c_platform_hygiene_test"
(cd "$root" && "$build/wave7_onda2c_platform_hygiene_test")
# Wave 7 Onda 3 (3A desc buffer/rings, 3B mem watch/tex XXH3, 3C OPAQUE_FD/D24S8/ARMv8.2, 3D content/disc/UI, 3E #153 pause guard).
"${cxx[@]}" "${flags[@]}" -Wno-attributes "$test/wave7_onda3a_vk_desc_rings_test.cc" -o "$build/wave7_onda3a_vk_desc_rings_test"
"$build/wave7_onda3a_vk_desc_rings_test" "$cpp"
"${cxx[@]}" "${flags[@]}" -Wno-attributes -pthread "$test/wave7_onda3b_mem_watch_tex_test.cc" -o "$build/wave7_onda3b_mem_watch_tex_test"
"$build/wave7_onda3b_mem_watch_tex_test" "$cpp"
"${cxx[@]}" "${flags[@]}" -Wno-attributes "$test/wave7_onda3c_ram_d24_arch_test.cc" -o "$build/wave7_onda3c_ram_d24_arch_test"
"$build/wave7_onda3c_ram_d24_arch_test" "$root"
"${cxx[@]}" "${flags[@]}" -Wno-attributes "$test/wave7_onda3d_content_disc_test.cc" -o "$build/wave7_onda3d_content_disc_test"
"$build/wave7_onda3d_content_disc_test" "$root"
"${cxx[@]}" "${flags[@]}" -Wno-attributes -pthread "$test/wave7_onda3e_pause_guard_test.cc" -o "$build/wave7_onda3e_pause_guard_test"
"$build/wave7_onda3e_pause_guard_test" "$root"
"${cxx[@]}" "${flags[@]}" -Wno-attributes -pthread "$test/wave7_onda3f_readback_fix_test.cc" -o "$build/wave7_onda3f_readback_fix_test"
"$build/wave7_onda3f_readback_fix_test" "$root"
# Wave 7 Onda 4 (4A FP16 CAS/SGSR + D24S8 + Mali/PanVK, 4B Pause/XMA fix + OPAQUE_FD Ph2, 4C XSAV JNI + Android clean-room).
"${cxx[@]}" "${flags[@]}" -Wno-attributes "$test/wave7_onda4a_gpu_mobile_test.cc" -o "$build/wave7_onda4a_gpu_mobile_test"
"$build/wave7_onda4a_gpu_mobile_test" "$cpp"
"${cxx[@]}" "${flags[@]}" -Wno-attributes -pthread "$test/wave7_onda4b_ram_pause_fix_test.cc" -o "$build/wave7_onda4b_ram_pause_fix_test"
"$build/wave7_onda4b_ram_pause_fix_test" "$root"
"${cxx[@]}" "${flags[@]}" -Wno-attributes "$test/wave7_onda4c_xsav_jni_contract_test.cc" -o "$build/wave7_onda4c_xsav_jni_contract_test"
"$build/wave7_onda4c_xsav_jni_contract_test" "$root"
# Wave 7 Onda 5 (5B ZeroFG FP16 parity + CAS 5-tap docs + ARLC V2 A64 codegen fingerprint).
"${cxx[@]}" "${flags[@]}" -Wno-attributes "$test/wave7_onda5b_engine_p2_test.cc" -o "$build/wave7_onda5b_engine_p2_test"
"$build/wave7_onda5b_engine_p2_test" "$cpp"
# RC 0.5.0 pre-PR fix #160 (Android/Linux dladdr fiber crash symbolization).
"${cxx[@]}" "${flags[@]}" -Wno-attributes "$test/fiber_crash_dladdr_test.cc" -o "$build/fiber_crash_dladdr_test"
"$build/fiber_crash_dladdr_test" "$cpp"
# RC 0.5.0 root fix: Fable II MSAA float24 sample-rate shading & D24S8 probe.
"${cxx[@]}" "${flags[@]}" -Wno-attributes "$test/gpu_float24_sample_rate_test.cc" -o "$build/gpu_float24_sample_rate_test"
"$build/gpu_float24_sample_rate_test" "$cpp"
# RC 0.5.0 root fix: WWE 2K15 (#174) SPIR-V dynamic float constant OOB bounds check.
"${cxx[@]}" "${flags[@]}" -Wno-attributes "$test/gpu_spirv_const_oob_test.cc" -o "$build/gpu_spirv_const_oob_test"
"$build/gpu_spirv_const_oob_test" "$cpp"
# RC 0.5.0 root fix: Forza Horizon 1 & 2 (#65) merge_tiling_bands intra-band replay & 64-bit bin select.
"${cxx[@]}" "${flags[@]}" -Wno-attributes "$test/gpu_tiling_band_merge_test.cc" -o "$build/gpu_tiling_band_merge_test"
"$build/gpu_tiling_band_merge_test" "$cpp"
# v0.5.1 Wave A & B: UMA/ADPF/SPIR-V non-finite (BUG-09/10/16/20), in-pass resolve (BUG-01..04/12), merge_tiling_bands (BUG-05..08).
"${cxx[@]}" "${flags[@]}" -Wno-attributes -pthread "$test/v051_wave_a_logic_test.cc" -o "$build/v051_wave_a_logic_test"
"$build/v051_wave_a_logic_test" "$root"
"${cxx[@]}" "${flags[@]}" -Werror "$test/in_pass_resolve_logic_test.cc" -o "$build/in_pass_resolve_logic_test"
"$build/in_pass_resolve_logic_test" "$cpp"
"${cxx[@]}" "${flags[@]}" -Werror "$test/tiling_band_merge_logic_test.cc" -o "$build/tiling_band_merge_logic_test"
"$build/tiling_band_merge_logic_test" "$cpp"
# RC 0.5.0 root fix: XmaContextNew concurrency/atomics/parser & GuestScheduler XMA fiber fairness (#66/#167/COD).
"${cxx[@]}" "${flags[@]}" -Wno-attributes -pthread "$test/xma_context_concurrency_test.cc" -o "$build/xma_context_concurrency_test"
"$build/xma_context_concurrency_test" "$cpp"
"${cxx[@]}" "${flags[@]}" -Wno-attributes -pthread "$test/guest_scheduler_fairness_xma_test.cc" -o "$build/guest_scheduler_fairness_xma_test"
"$build/guest_scheduler_fairness_xma_test" "$cpp"
# v0.5.1 Wave C CPU/Kernel (BUG-18 direct-ready WakeForSignal/WakeCpu/XEvent::Pulse, BUG-17 HLE fast-paths & A64 inline).
"${cxx[@]}" "${flags[@]}" -Wno-attributes -pthread "$test/v051_wave_c_cpu_test.cc" -o "$build/v051_wave_c_cpu_test"
"$build/v051_wave_c_cpu_test" "$cpp"
# v0.5.1 Wave C GPU (BUG-19 strict ZPD on-demand lock-free physical read-watch).
"${cxx[@]}" "${flags[@]}" -Werror -pthread "$test/zpd_strict_watch_logic_test.cc" -o "$build/zpd_strict_watch_logic_test"
"$build/zpd_strict_watch_logic_test" "$cpp"
# v0.5.1 Wave D (BUG-14/15 resolve-dest promotion/columns/2D arrays).
"${cxx[@]}" "${flags[@]}" -Werror "$test/v051_wave_d_resolve_dest_test.cc" -o "$build/v051_wave_d_resolve_dest_test"
"$build/v051_wave_d_resolve_dest_test" "$cpp"
# v0.5.1 Wave D (BUG-13 split D24S8 precision probe & aliasing guard).
"${cxx[@]}" "${flags[@]}" -Werror -pthread "$test/v051_wave_d_d24s8_probe_test.cc" -o "$build/v051_wave_d_d24s8_probe_test"
"$build/v051_wave_d_d24s8_probe_test" "$cpp"
# v0.5.1 Wave D (BUG-21 VK_EXT_sample_locations & depth_bias auto-fallback).
"${cxx[@]}" "${flags[@]}" -Werror "$test/v051_wave_d_sample_locations_test.cc" -o "$build/v051_wave_d_sample_locations_test"
"$build/v051_wave_d_sample_locations_test" "$cpp"
# v0.5.1 Wave D (BUG-22 DrawReplacesArea multi-RT, depth/stencil aspect split & 4x->2x clear).
"${cxx[@]}" "${flags[@]}" -Werror "$test/v051_wave_d_draw_replaces_test.cc" -o "$build/v051_wave_d_draw_replaces_test"
"$build/v051_wave_d_draw_replaces_test" "$cpp"
# v0.5.1 Wave D (BUG-23 VFS cache partition isolation, LRU quota & 6 GiB guard).
"${cxx[@]}" "${flags[@]}" -Werror "$test/v051_wave_d_vfs_cache_test.cc" -o "$build/v051_wave_d_vfs_cache_test"
"$build/v051_wave_d_vfs_cache_test" "$cpp"
# v0.5.1 Xenolith Lote 1 (A2: SPIR-V translator fixes + kLineLoop IB).
"${cxx[@]}" "${flags[@]}" -Werror "$test/xenolith_spirv_lineloop_test.cc" -o "$build/xenolith_spirv_lineloop_test"
"$build/xenolith_spirv_lineloop_test" "$cpp"
# v0.5.1 Xenolith Lote 1 (A6: AAudio DrainWhileDisconnected deadlock fix + stall watchdog).
"${cxx[@]}" "${flags[@]}" -Werror -pthread "$test/xenolith_aaudio_watchdog_test.cc" -o "$build/xenolith_aaudio_watchdog_test"
"$build/xenolith_aaudio_watchdog_test" "$cpp"
# v0.5.1 Xenolith Lote 1 (A7/B8/B9/B10/B15: Mali stability, acquire semaphore, held signals, CMake glob, CP Pause).
"${cxx[@]}" "${flags[@]}" -Werror -pthread "$test/xenolith_mali_stability_cp_test.cc" -o "$build/xenolith_mali_stability_cp_test"
"$build/xenolith_mali_stability_cp_test" "$cpp"
# v0.5.1 Xenolith Lote 1 (A1/A9/B14/B16/B17: Qualcomm zero-copy guard, submission budget, resolution scale, host_condition quirks, probe).
"${cxx[@]}" "${flags[@]}" -Werror -pthread "$test/xenolith_gpu_quirks_budget_test.cc" -o "$build/xenolith_gpu_quirks_budget_test"
"$build/xenolith_gpu_quirks_budget_test" "$cpp"
# v0.5.1 Xenolith Lote 1 (A8: bit_range::AnySetInRange, arm64_simd CopyAndSwap/scanners, Guard D3/D4).
"${cxx[@]}" "${flags[@]}" -Werror "$test/xenolith_simd_bitrange_test.cc" -o "$build/xenolith_simd_bitrange_test"
"$build/xenolith_simd_bitrange_test" "$cpp"
# v0.5.1 Xenolith Lote 2 (A8 LDAPR, A3 [membase, wN, uxtw]+FP swap, A4 cross-block FPCR + TryEmitInlineHleSync guard).
"${cxx[@]}" "${flags[@]}" -Werror -pthread "$test/xenolith_a64_fpcr_codegen_test.cc" -o "$build/xenolith_a64_fpcr_codegen_test"
"$build/xenolith_a64_fpcr_codegen_test" "$cpp"
# v0.5.1 Xenolith Lote 2 (B1 vexptefp/vlogefp leaf helpers, B2 vmrghb/lb, B3 LoadV128Const, B5 A64/PPC opts & Guard D4).
"${cxx[@]}" "${flags[@]}" -Werror -pthread "$test/xenolith_a64_b1_b5_test.cc" -o "$build/xenolith_a64_b1_b5_test"
"$build/xenolith_a64_b1_b5_test" "$cpp"
# v0.5.1 Xenolith Lote 2 (B4 Mbed TLS ARMv8 crypto + RtlComputeCrc32 HW + Guards D3/D6).
mbed_dir="$cpp/xenia/third_party/mbedtls"
mbed_xenia="$cpp/xenia/third_party/mbedtls-xenia"
mbed_objs=()
for mbed_c in "$mbed_dir/library/aes.c" "$mbed_dir/library/aesce.c" "$mbed_dir/library/sha1.c" "$mbed_dir/library/sha256.c" "$mbed_dir/library/platform_util.c" "$mbed_xenia/sha1_armv8.c"; do
    mbed_obj="$build/mbedtls_$(basename "${mbed_c%.c}").o"
    "${cxx[@]}" -x c -std=c17 -O1 -Wall -Wextra -Wno-unused-parameter -I "$mbed_dir/include" -I "$mbed_xenia" '-DMBEDTLS_CONFIG_FILE="xenia_mbedtls_config.h"' -c "$mbed_c" -o "$mbed_obj"
    mbed_objs+=("$mbed_obj")
done
"${cxx[@]}" "${flags[@]}" -Werror -pthread -I "$mbed_dir/include" -I "$mbed_xenia" '-DMBEDTLS_CONFIG_FILE="xenia_mbedtls_config.h"' "$test/xenolith_crypto_crc32_test.cc" "${mbed_objs[@]}" -o "$build/xenolith_crypto_crc32_test"
"$build/xenolith_crypto_crc32_test" "$cpp"
# v0.5.1 Xenolith Lote 2 (A5 VFS cache0/cache1 + Guards D5/D7, B6 XTimer ABBA, B7 Relaunch, B11 STFS save_xuid).
"${cxx[@]}" "${flags[@]}" -Werror -pthread "$test/xenolith_vfs_xtimer_relaunch_test.cc" -o "$build/xenolith_vfs_xtimer_relaunch_test"
"$build/xenolith_vfs_xtimer_relaunch_test" "$cpp"
# XSAV v2/v3 core + adversarial suites (lz4.c + byte_stream.cc + xxhash header-only).
for xsav_name in xsav_v2_logic_test xsav_v2_adversarial_test; do
    if [[ -f "$test/$xsav_name.cc" ]]; then
        "${cxx[@]}" "${flags[@]}" -Wno-attributes -pthread \
            "$test/$xsav_name.cc" \
            "$cpp/xenia/src/xenia/base/byte_stream.cc" \
            "$cpp/xenia/third_party/lz4/lz4.c" \
            -o "$build/$xsav_name"
        "$build/$xsav_name" "$cpp"
    fi
done
# RC 0.5.1 #187: fiber TLS pin across RunBlockingIo/BlockCurrentThread & xe_global_mutex multi-thread stress.
"${cxx[@]}" "${flags[@]}" -Wno-attributes -Wno-unused-function -Wno-sign-compare -Werror -pthread "$test/fiber_tls_migration_test.cc" \
    "$cpp/xenia/src/xenia/base/mutex.cc" -o "$build/fiber_tls_migration_test"
"$build/fiber_tls_migration_test" "$cpp"
# Host threads and APC delivery (Thread::QueueUserCallback) on the fork's Android
# path (XE_PLATFORM_xendroid), so only with the NDK; Xenia's headers need clang.
if [[ -n "${XENDROID_NDK:-}" ]]; then
    xbase="$cpp/xenia/src/xenia/base"
    xvfs="$cpp/xenia/src/xenia/vfs"
    "${cxx[@]}" "${flags[@]}" -DFMT_HEADER_ONLY "$test/threading_apc_test.cc" "$xbase/threading_posix.cc" \
        "$xbase/threading.cc" "$xbase/threading_timer_queue.cc" "$xbase/clock_posix.cc" -o "$build/threading_apc_test"
    "$build/threading_apc_test"
    "${cxx[@]}" "${flags[@]}" -I "$cpp/xenia/third_party/fmt/include" -DFMT_HEADER_ONLY \
        -ffunction-sections -fdata-sections -Wl,--gc-sections \
        "$test/vfs_save_cache_test.cc" \
        "$xvfs/virtual_file_system.cc" "$xvfs/device.cc" "$xvfs/entry.cc" \
        "$xvfs/devices/host_path_device.cc" "$xvfs/devices/host_path_entry.cc" "$xvfs/devices/host_path_file.cc" \
        "$xvfs/devices/null_device.cc" "$xvfs/devices/null_entry.cc" "$xvfs/devices/null_file.cc" \
        "$xbase/filesystem.cc" "$xbase/filesystem_posix.cc" "$xbase/filesystem_wildcard.cc" \
        "$xbase/mapped_memory_posix.cc" "$xbase/mutex.cc" "$xbase/string.cc" "$xbase/string_buffer.cc" \
        "$xbase/utf8.cc" "$xbase/cvar.cc" "$xbase/clock_posix.cc" \
        -o "$build/vfs_save_cache_test"
    "$build/vfs_save_cache_test" "$build/vfs-save-cache-scratch"
else
    echo "threading_apc_test: skipped (set XENDROID_NDK: it tests the Android build's code path)"
fi
