// Xenolith Lote 1 Commit 4 (A1 + A9 + B14 + B16 + B17 + Guards D1/D8/D9/D10/D11):
// - A1: Qualcomm proprietary zero-copy disable (VK_DRIVER_ID_QUALCOMM_PROPRIETARY,
//   zero impact on Turnip, Guard D9; <= 6 GiB dense low-RAM OOM guard, Guard D11)
//   + Split/Second quirk (0x425607E7).
// - A9: vulkan_submission_gpu_budget_ms + vulkan_submission_max_commands +
//   decoupled 128-slot frame / 32-slot detail timestamp rings + async submit
//   worker SPSC K=4 compatibility.
// - B14: Presenter::ApplyPresentResolutionScale (present_resolution_scale_percent,
//   present_max_height, anti-double-scale).
// - B16: host_condition in game_quirks.cc using clean Vulkan driver identity
//   (no /dev/mali0 - D9), Forza Horizon 1/2 Mali + Adreno<700, Left 4 Dead fast
//   readback (no SIGSEGV hook - D1), no unverified AC1 strict occlusion (D8),
//   no vulkan_mali_r44_compatibility (D10), debug.xendroid.sched_dump.
// - B17: vulkan_guest_output_probe diagnostic (frame 600/3000, default false).
//
// Compile (Windows / WSL2 / TSan):
//   g++ -std=c++20 -O1 -g -fsanitize=thread -Wall -Wextra -Werror -pthread
//       -DXENIA_GPU_DRAW_CUTS_PURE_LOGIC_ONLY=1
//       -I emulator-core/src/main/cpp/xenia/src
//       emulator-core/src/test/cpp/xenolith_gpu_quirks_budget_test.cc
//       -o xenolith_gpu_quirks_budget_test
//   ./xenolith_gpu_quirks_budget_test <emulator-core/src/main/cpp>

#define XENIA_GPU_DRAW_CUTS_PURE_LOGIC_ONLY 1
#include "xenia/game_quirks.h"
#include "xenia/gpu/vulkan/vulkan_command_processor.h"
#include "xenia/gpu/vulkan/vulkan_driver_quirks.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace {

using namespace xe::gpu::vulkan;
namespace gq = xe::game_quirks;

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                    \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "[FAIL] %s:%d: EXPECT_TRUE(%s)\n", __FILE__,      \
                   __LINE__, #cond);                                         \
      ++g_failures;                                                          \
    }                                                                        \
  } while (0)

#define EXPECT_FALSE(cond) EXPECT_TRUE(!(cond))

#define EXPECT_EQ(a, b)                                                      \
  do {                                                                       \
    const auto _va = (a);                                                    \
    const auto _vb = (b);                                                    \
    if (!(_va == _vb)) {                                                     \
      std::fprintf(stderr, "[FAIL] %s:%d: EXPECT_EQ(%s, %s)\n", __FILE__,    \
                   __LINE__, #a, #b);                                        \
      ++g_failures;                                                          \
    }                                                                        \
  } while (0)

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  EXPECT_TRUE(in.is_open());
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

// Mirrors Presenter::ComputePresentResolutionScale (B14).
void ComputePresentResolutionScaleModel(
    int32_t scale_percent, int32_t max_height_cap, uint32_t& width,
    uint32_t& height, uint32_t& last_in_width, uint32_t& last_in_height,
    uint32_t& last_out_width, uint32_t& last_out_height) {
  const uint32_t percent =
      uint32_t(std::min(std::max(scale_percent, 25), 100));
  const uint32_t max_height =
      uint32_t(std::min(std::max(max_height_cap, 0), 4095));
  if (percent >= 100 && !max_height && !last_out_width) {
    return;
  }
  if (last_out_width &&
      (last_out_width != last_in_width || last_out_height != last_in_height) &&
      width == last_out_width && height == last_out_height) {
    width = last_in_width;
    height = last_in_height;
  }
  const uint32_t in_width = width;
  const uint32_t in_height = height;
  if (percent < 100) {
    width = std::max(uint32_t(1), (width * percent + 50) / 100);
    height = std::max(uint32_t(1), (height * percent + 50) / 100);
  }
  const uint32_t short_side = std::min(width, height);
  if (max_height && short_side > max_height) {
    width = std::max(
        uint32_t(1),
        uint32_t((uint64_t(width) * max_height + short_side / 2) / short_side));
    height = std::max(uint32_t(1),
                      uint32_t((uint64_t(height) * max_height +
                                short_side / 2) /
                               short_side));
  }
  last_in_width = in_width;
  last_in_height = in_height;
  last_out_width = width;
  last_out_height = height;
}

void TestQualcommZeroCopyPolicyA1AndGuardsD9D11() {
  // Non-Qualcomm drivers (Turnip, PanVK, Arm Mali): NEVER affected (Guard D9).
  for (uint32_t drv : {kVkDriverIdMesaTurnip, kVkDriverIdMesaPanvk,
                       kVkDriverIdArmProprietary, kVkDriverIdMesaRadv}) {
    const auto d = EvaluateQualcommGuestRamImportPolicy(
        drv, /*vulkan_guest_ram_import=*/true,
        /*shared_memory_zero_copy_qualcomm=*/false, /*total_ram_mib=*/12288,
        /*sparse_shared_memory_effective=*/false);
    EXPECT_TRUE(d.allow_import);
    EXPECT_FALSE(d.disabled_for_qualcomm);
    EXPECT_FALSE(d.kept_for_low_ram_guard);
  }

  // Qualcomm proprietary on > 6 GiB (8 / 12 GiB): zero-copy OFF by default.
  {
    const auto d = EvaluateQualcommGuestRamImportPolicy(
        kVkDriverIdQualcommProprietary, true, false, 8192, false);
    EXPECT_FALSE(d.allow_import);
    EXPECT_TRUE(d.disabled_for_qualcomm);
    EXPECT_FALSE(d.kept_for_low_ram_guard);
  }

  // Guard D11: Qualcomm proprietary on 4-6 GiB with dense 512 MiB fallback ->
  // keep zero-copy import enabled to prevent OOM/LMK kill.
  for (uint64_t low_ram : {uint64_t(4096), uint64_t(6144)}) {
    const auto d = EvaluateQualcommGuestRamImportPolicy(
        kVkDriverIdQualcommProprietary, true, false, low_ram,
        /*sparse_shared_memory_effective=*/false);
    EXPECT_TRUE(d.allow_import);
    EXPECT_FALSE(d.disabled_for_qualcomm);
    EXPECT_TRUE(d.kept_for_low_ram_guard);
  }

  // Qualcomm proprietary on 6 GiB when sparse shared memory IS effectively
  // active: safe to disable zero-copy without +512 MiB dense duplication.
  {
    const auto d = EvaluateQualcommGuestRamImportPolicy(
        kVkDriverIdQualcommProprietary, true, false, 6144,
        /*sparse_shared_memory_effective=*/true);
    EXPECT_FALSE(d.allow_import);
    EXPECT_TRUE(d.disabled_for_qualcomm);
    EXPECT_FALSE(d.kept_for_low_ram_guard);
  }

  // Split/Second quirk (shared_memory_zero_copy_qualcomm = true): allows import.
  {
    const auto d = EvaluateQualcommGuestRamImportPolicy(
        kVkDriverIdQualcommProprietary, true, true, 12288, false);
    EXPECT_TRUE(d.allow_import);
    EXPECT_FALSE(d.disabled_for_qualcomm);
  }

  // Global kill-switch vulkan_guest_ram_import = false overrides everything.
  {
    const auto d = EvaluateQualcommGuestRamImportPolicy(
        kVkDriverIdQualcommProprietary, false, true, 4096, false);
    EXPECT_FALSE(d.allow_import);
  }
}

void TestSubmissionBudgetAndDecoupledTimestampRingsA9() {
  // Auto (-1) GPU budget: 400 ms on Qualcomm proprietary, 0 elsewhere.
  EXPECT_EQ(
      EffectiveSubmissionGpuBudgetMs(kVkDriverIdQualcommProprietary, -1), 400);
  EXPECT_EQ(EffectiveSubmissionGpuBudgetMs(kVkDriverIdMesaTurnip, -1), 0);
  EXPECT_EQ(EffectiveSubmissionGpuBudgetMs(kVkDriverIdArmProprietary, -1), 0);
  EXPECT_EQ(EffectiveSubmissionGpuBudgetMs(kVkDriverIdQualcommProprietary, 0),
            0);
  EXPECT_EQ(EffectiveSubmissionGpuBudgetMs(kVkDriverIdMesaTurnip, 250), 250);

  // Auto (-1) max commands: 50 (<= 4.5 GB), 200 (<= 6.5 GB), 0 (> 6.5 GB) on
  // Qualcomm proprietary; always 0 on Turnip/Mali.
  EXPECT_EQ(
      EffectiveSubmissionMaxCommands(kVkDriverIdQualcommProprietary, -1, 4096),
      50u);
  EXPECT_EQ(
      EffectiveSubmissionMaxCommands(kVkDriverIdQualcommProprietary, -1, 4608),
      50u);
  EXPECT_EQ(
      EffectiveSubmissionMaxCommands(kVkDriverIdQualcommProprietary, -1, 6144),
      200u);
  EXPECT_EQ(
      EffectiveSubmissionMaxCommands(kVkDriverIdQualcommProprietary, -1, 6656),
      200u);
  EXPECT_EQ(
      EffectiveSubmissionMaxCommands(kVkDriverIdQualcommProprietary, -1, 8192),
      0u);
  EXPECT_EQ(EffectiveSubmissionMaxCommands(kVkDriverIdMesaTurnip, -1, 4096),
            0u);
  EXPECT_EQ(EffectiveSubmissionMaxCommands(kVkDriverIdArmProprietary, -1, 4096),
            0u);
  EXPECT_EQ(EffectiveSubmissionMaxCommands(kVkDriverIdMesaTurnip, 75, 12288),
            75u);

  // Work units & EMA update.
  const double u =
      ComputeSubmissionWorkUnits(50, 4, 10, 262144 * 2, 4194304 * 1);
  EXPECT_TRUE(std::fabs(u - (50.0 + 16.0 + 20.0 + 2.0 + 1.0)) < 1e-9);

  // Units < 16 ignored.
  EXPECT_EQ(UpdateSubmissionGpuNsPerUnit(2.0e6, 15.0, 500'000'000ULL), 2.0e6);
  // Slower sample rises immediately.
  EXPECT_EQ(UpdateSubmissionGpuNsPerUnit(2.0e6, 20.0, 100'000'000ULL), 5.0e6);
  // Faster sample decays by 1/8 of the difference.
  const double decayed =
      UpdateSubmissionGpuNsPerUnit(5.0e6, 20.0, 20'000'000ULL);
  EXPECT_TRUE(std::fabs(decayed - (5.0e6 + (1.0e6 - 5.0e6) * 0.125)) < 1e-3);

  // Decoupled 128-slot frame ring vs 32-slot detail ring.
  xe::gpu::draw_cuts::TimestampSlotRingGuard<128> frame_guard;
  xe::gpu::draw_cuts::TimestampSlotRingGuard<32> detail_guard;
  for (uint64_t sub = 1; sub <= 64; ++sub) {
    const uint32_t fs_slot =
        frame_guard.TryAcquireSlot(sub, /*completed=*/0, /*oldest_unread=*/1);
    EXPECT_EQ(fs_slot, uint32_t(sub % 128));
    frame_guard.CommitSlot(fs_slot, sub);

    const uint32_t det_slot =
        detail_guard.TryAcquireSlot(sub, /*completed=*/0, /*oldest_unread=*/1);
    if (sub <= 31) {
      EXPECT_EQ(det_slot, uint32_t(sub % 32));
      detail_guard.CommitSlot(det_slot, sub);
    } else {
      EXPECT_EQ(det_slot,
                xe::gpu::draw_cuts::TimestampSlotRingGuard<32>::kInvalidSlot);
    }
  }
}

void TestVulkanDriverIdentityForQuirksB16() {
  gq::ResetRecordedVulkanDriverIdentityForTest();
  EXPECT_EQ(gq::GetRecordedVulkanDriverKind(),
            gq::RecordedVulkanDriverKind::kUnknown);

  // Arm Mali proprietary -> kArmProprietary.
  gq::RecordVulkanDriverIdentity(kVendorIdArm, kVkDriverIdArmProprietary, 0,
                                 "Mali-G615 MC6", true, false, false);
  EXPECT_EQ(gq::GetRecordedVulkanDriverKind(),
            gq::RecordedVulkanDriverKind::kArmProprietary);
  EXPECT_EQ(gq::GetRecordedVulkanAdrenoModel(), 0);

  // Mesa PanVK -> kMesaPanvk (NEVER kArmProprietary, Guard D9!).
  gq::RecordVulkanDriverIdentity(kVendorIdArm, kVkDriverIdMesaPanvk, 0,
                                 "Mali-G615 (PanVK)", false, true, false);
  EXPECT_EQ(gq::GetRecordedVulkanDriverKind(),
            gq::RecordedVulkanDriverKind::kMesaPanvk);

  // Mesa Turnip on Adreno 650 -> kMesaTurnip + Adreno model 650 (< 700).
  gq::RecordVulkanDriverIdentity(kVendorIdQualcomm, kVkDriverIdMesaTurnip,
                                 0x06050000u, "Turnip Adreno (TM) 650", false,
                                 false, false);
  EXPECT_EQ(gq::GetRecordedVulkanDriverKind(),
            gq::RecordedVulkanDriverKind::kMesaTurnip);
  EXPECT_EQ(gq::GetRecordedVulkanAdrenoModel(), 650);
  EXPECT_TRUE(gq::IsAdrenoBelow700Model(gq::GetRecordedVulkanAdrenoModel()));

  // Qualcomm proprietary on Adreno 830 -> kQualcommProprietary + model 830.
  gq::RecordVulkanDriverIdentity(kVendorIdQualcomm,
                                 kVkDriverIdQualcommProprietary, 0x44050000u,
                                 "Adreno (TM) 830", false, false, true);
  EXPECT_EQ(gq::GetRecordedVulkanDriverKind(),
            gq::RecordedVulkanDriverKind::kQualcommProprietary);
  EXPECT_EQ(gq::GetRecordedVulkanAdrenoModel(), 830);
  EXPECT_FALSE(gq::IsAdrenoBelow700Model(gq::GetRecordedVulkanAdrenoModel()));

  gq::ResetRecordedVulkanDriverIdentityForTest();
}

void TestPresentResolutionScaleB14() {
  uint32_t liw = 0, lih = 0, low = 0, loh = 0;

  // Defaults (100%, 0) -> pure no-op.
  uint32_t w = 2712, h = 1220;
  ComputePresentResolutionScaleModel(100, 0, w, h, liw, lih, low, loh);
  EXPECT_EQ(w, 2712u);
  EXPECT_EQ(h, 1220u);
  EXPECT_EQ(low, 0u);

  // max_height = 720 on 2712x1220 -> 1601x720.
  ComputePresentResolutionScaleModel(100, 720, w, h, liw, lih, low, loh);
  EXPECT_EQ(w, 1601u);
  EXPECT_EQ(h, 720u);

  // Re-entering with Android reporting the previous swapchain buffer (1601x720)
  // MUST NOT scale down a second time!
  ComputePresentResolutionScaleModel(100, 720, w, h, liw, lih, low, loh);
  EXPECT_EQ(w, 1601u);
  EXPECT_EQ(h, 720u);

  // Portrait orientation (1220x2712) scales short side (width) to 720 -> 720x1601.
  w = 1220;
  h = 2712;
  ComputePresentResolutionScaleModel(100, 720, w, h, liw, lih, low, loh);
  EXPECT_EQ(w, 720u);
  EXPECT_EQ(h, 1601u);

  // 50% on 2560x1440 -> 1280x720.
  liw = lih = low = loh = 0;
  w = 2560;
  h = 1440;
  ComputePresentResolutionScaleModel(50, 0, w, h, liw, lih, low, loh);
  EXPECT_EQ(w, 1280u);
  EXPECT_EQ(h, 720u);
}

void TestSourceContractsAndCategoryDGuards(
    const std::filesystem::path& cpp_root) {
  const auto xenia = cpp_root / "xenia/src/xenia";

  const std::string gq_cc = ReadFile(xenia / "game_quirks.cc");
  const std::string vsm_cc = ReadFile(xenia / "gpu/vulkan/vulkan_shared_memory.cc");
  const std::string vcp_cc = ReadFile(xenia / "gpu/vulkan/vulkan_command_processor.cc");
  const std::string vcp_h = ReadFile(xenia / "gpu/vulkan/vulkan_command_processor.h");
  const std::string vdev_cc = ReadFile(xenia / "ui/vulkan/vulkan_device.cc");
  const std::string vrtc_cc = ReadFile(xenia / "gpu/vulkan/vulkan_render_target_cache.cc");
  const std::string pres_cc = ReadFile(xenia / "ui/presenter.cc");
  const std::string sched_cc = ReadFile(xenia / "kernel/guest_scheduler.cc");

  // Guard D1: NEVER port UmaExactPostReadHook.
  EXPECT_TRUE(vcp_cc.find("UmaExactPostReadHook") == std::string::npos);

  // Guard D8: NEVER add unverified AC1 (0x555307D4) occlusion_query=strict.
  EXPECT_TRUE(gq_cc.find("0x555307D4") == std::string::npos);

  // Guard D9: NEVER probe /dev/mali0 in game_quirks or vulkan_device.
  EXPECT_TRUE(gq_cc.find("/dev/mali0") == std::string::npos);
  EXPECT_TRUE(vdev_cc.find("/dev/mali0") == std::string::npos);

  // Guard D10: NEVER port vulkan_mali_r44_compatibility.
  EXPECT_TRUE(vdev_cc.find("vulkan_mali_r44_compatibility") == std::string::npos);
  EXPECT_TRUE(vrtc_cc.find("maliBlockRenderTargetShortcuts") == std::string::npos);

  // A1 contracts.
  EXPECT_TRUE(vsm_cc.find("DEFINE_bool(\n    shared_memory_zero_copy_qualcomm, false,") !=
                  std::string::npos ||
              vsm_cc.find("shared_memory_zero_copy_qualcomm, false,") !=
                  std::string::npos);
  EXPECT_TRUE(vsm_cc.find("EvaluateQualcommGuestRamImportPolicy(") !=
              std::string::npos);
  EXPECT_TRUE(gq_cc.find("0x425607E7") != std::string::npos);
  EXPECT_TRUE(gq_cc.find("shared_memory_zero_copy_qualcomm") !=
              std::string::npos);

  // A9 contracts.
  EXPECT_TRUE(vcp_h.find("static constexpr uint32_t kFrameTimestampSlots = 128;") !=
              std::string::npos);
  EXPECT_TRUE(vcp_h.find("detail_timestamp_slot_guard_") != std::string::npos);
  EXPECT_TRUE(vcp_cc.find("vulkan_submission_gpu_budget_ms") != std::string::npos);
  EXPECT_TRUE(vcp_cc.find("vulkan_submission_max_commands") != std::string::npos);
  EXPECT_TRUE(vcp_cc.find("EndSubmissionIfTooLarge();") != std::string::npos);
  EXPECT_TRUE(vcp_cc.find("ConsumeSubmissionGpuTimes();") != std::string::npos);

  // B14 contracts.
  EXPECT_TRUE(pres_cc.find("present_resolution_scale_percent, 100,") !=
              std::string::npos);
  EXPECT_TRUE(pres_cc.find("present_max_height, 0,") != std::string::npos);
  EXPECT_TRUE(pres_cc.find("ApplyPresentResolutionScale(surface_width, surface_height);") !=
              std::string::npos);

  // B16 contracts.
  EXPECT_TRUE(gq_cc.find("bool (*host_condition)() = nullptr;") !=
              std::string::npos);
  EXPECT_TRUE(gq_cc.find("IsArmMaliProprietaryDriver") != std::string::npos);
  EXPECT_TRUE(gq_cc.find("IsQualcommProprietaryDriver") != std::string::npos);
  EXPECT_TRUE(gq_cc.find("IsAdrenoBelow700") != std::string::npos);
  EXPECT_TRUE(gq_cc.find("0x45410830") != std::string::npos);
  EXPECT_TRUE(sched_cc.find("debug.xendroid.sched_dump") != std::string::npos);

  // B17 contracts.
  EXPECT_TRUE(vcp_cc.find("vulkan_guest_output_probe, false,") !=
              std::string::npos);
  EXPECT_TRUE(vcp_cc.find("[GUEST-OUTPUT-PROBE]") != std::string::npos);
}

}  // namespace

int main(int argc, char** argv) {
  TestQualcommZeroCopyPolicyA1AndGuardsD9D11();
  TestSubmissionBudgetAndDecoupledTimestampRingsA9();
  TestVulkanDriverIdentityForQuirksB16();
  TestPresentResolutionScaleB14();
  if (argc > 1) {
    TestSourceContractsAndCategoryDGuards(std::filesystem::path(argv[1]));
  }
  if (g_failures != 0) {
    std::fprintf(stderr, "xenolith_gpu_quirks_budget_test: %d FAILURE(S)\n",
                 g_failures);
    return 1;
  }
  std::printf("xenolith_gpu_quirks_budget_test: ALL TESTS PASSED\n");
  return 0;
}
