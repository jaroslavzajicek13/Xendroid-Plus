// Xenolith Lote 1 Commit 3 (A7 + B8 + B9 + B10 + B15):
// - A7: Mali ClipDistance/CullDistance drop, Mali proprietary 32-bit index
//   indirection (via VK_DRIVER_ID_ARM_PROPRIETARY / ClassifyVulkanDriver, never
//   PanVK or /dev/mali0 - D9) + tessellation VS SSBO XeGuestIndexRaw,
//   kNever depth write disable, non-zero static stencil masks (0xFF).
// - B8: VulkanPresenter::ReinitializeAcquireSemaphore() + LogFaultInfo().
// - B9: CommandProcessor::AwaitHeldSignalsWriting includes held interrupts.
// - B10: CMake CONFIGURE_DEPENDS covers gpu/shaders/*.
// - B15: CommandProcessor::Pause() shared_ptr<Fence> + bounded WaitFor +
//   strict WaitForWorkerParkedForCheckpoint for XSAV Save/Restore.
//
// Compile (Windows / WSL2 / TSan):
//   g++ -std=c++20 -O1 -g -fsanitize=thread -Wall -Wextra -Werror -pthread
//       -I emulator-core/src/main/cpp/xenia/src
//       emulator-core/src/test/cpp/xenolith_mali_stability_cp_test.cc
//       -o xenolith_mali_stability_cp_test
//   ./xenolith_mali_stability_cp_test <emulator-core/src/main/cpp>

#include "xenia/gpu/vulkan/vulkan_driver_quirks.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace xe::gpu::vulkan;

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

// Mirrors CommandProcessor::AwaitHeldSignalsWriting (B9).
struct HeldSignalModel {
  uint32_t destination;  // 0 = interrupt, non-zero = memory write
  uint32_t physical_address;
};

size_t ComputeHeldSignalsToAwait(const std::vector<HeldSignalModel>& signals,
                                 uint32_t awaited_physical_address) {
  size_t await_count = signals.size();
  for (; await_count; --await_count) {
    const HeldSignalModel& s = signals[await_count - 1];
    if (!s.destination ||
        !((s.physical_address ^ awaited_physical_address) & 0x1FFFFFFFu)) {
      break;
    }
  }
  return await_count;
}

// Mirrors CommandProcessor::Pause / Resume / WaitForWorkerParkedForCheckpoint
// using shared_ptr<Fence> + resume_count_ + checkpoint cv (B15).
class MockPauseableFence {
 public:
  void Signal() {
    {
      std::lock_guard<std::mutex> lk(mu_);
      signaled_ = true;
    }
    cv_.notify_all();
  }
  bool WaitFor(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lk(mu_);
    return cv_.wait_for(lk, timeout, [&] { return signaled_; });
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  bool signaled_ = false;
};

class MockCommandProcessorPause {
 public:
  MockCommandProcessorPause() {
    worker_ = std::thread([this]() { WorkerLoop(); });
  }
  ~MockCommandProcessorPause() {
    {
      std::lock_guard<std::mutex> lk(queue_mu_);
      quit_ = true;
    }
    queue_cv_.notify_all();
    Resume();
    if (worker_.joinable()) {
      worker_.join();
    }
  }

  void SetWorkerDelay(std::chrono::milliseconds delay) {
    worker_delay_ms_.store(static_cast<int>(delay.count()),
                           std::memory_order_release);
  }

  bool Pause(std::chrono::milliseconds wait_timeout) {
    uint32_t rc = 0;
    {
      std::lock_guard<std::mutex> lk(cp_mu_);
      if (paused_.load(std::memory_order_relaxed)) {
        return true;
      }
      paused_.store(true, std::memory_order_release);
      rc = resume_count_.load(std::memory_order_relaxed);
      if (worker_parked_ && parked_resume_count_ != rc) {
        worker_parked_ = false;
      }
    }
    auto fence = std::make_shared<MockPauseableFence>();
    Enqueue([this, fence, rc]() {
      const int delay_ms = worker_delay_ms_.load(std::memory_order_acquire);
      if (delay_ms > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
      }
      bool should_park = false;
      {
        std::lock_guard<std::mutex> lk(cp_mu_);
        if (paused_.load(std::memory_order_relaxed) &&
            resume_count_.load(std::memory_order_relaxed) == rc) {
          worker_parked_ = true;
          parked_resume_count_ = rc;
          should_park = true;
        }
      }
      cp_cv_.notify_all();
      fence->Signal();
      while (should_park) {
        {
          std::unique_lock<std::mutex> rk(resume_mu_);
          resume_cv_.wait(rk, [this]() { return resume_event_signaled_; });
          resume_event_signaled_ = false;
        }
        std::lock_guard<std::mutex> lk(cp_mu_);
        if (resume_count_.load(std::memory_order_relaxed) != rc) {
          if (worker_parked_ && parked_resume_count_ == rc) {
            worker_parked_ = false;
          }
          should_park = false;
        }
      }
      on_resume_count_.fetch_add(1, std::memory_order_acq_rel);
    });
    return fence->WaitFor(wait_timeout);
  }

  void Resume() {
    {
      std::lock_guard<std::mutex> lk(cp_mu_);
      if (!paused_.load(std::memory_order_relaxed)) {
        return;
      }
      paused_.store(false, std::memory_order_release);
      worker_parked_ = false;
      resume_count_.fetch_add(1, std::memory_order_release);
      {
        std::lock_guard<std::mutex> rk(resume_mu_);
        resume_event_signaled_ = true;
      }
      resume_cv_.notify_one();
    }
    cp_cv_.notify_all();
  }

  bool WaitForWorkerParkedForCheckpoint(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lk(cp_mu_);
    if (!paused_.load(std::memory_order_relaxed)) {
      return false;
    }
    const uint32_t expected_rc = resume_count_.load(std::memory_order_relaxed);
    cp_cv_.wait_for(lk, timeout, [this, expected_rc]() {
      return !paused_.load(std::memory_order_relaxed) ||
             resume_count_.load(std::memory_order_relaxed) != expected_rc ||
             (worker_parked_ && parked_resume_count_ == expected_rc);
    });
    return paused_.load(std::memory_order_relaxed) &&
           resume_count_.load(std::memory_order_relaxed) == expected_rc &&
           worker_parked_ && parked_resume_count_ == expected_rc;
  }

  uint32_t on_resume_count() const {
    return on_resume_count_.load(std::memory_order_acquire);
  }

 private:
  void Enqueue(std::function<void()> fn) {
    {
      std::lock_guard<std::mutex> lk(queue_mu_);
      fns_.push(std::move(fn));
    }
    queue_cv_.notify_one();
  }

  void WorkerLoop() {
    for (;;) {
      std::function<void()> fn;
      {
        std::unique_lock<std::mutex> lk(queue_mu_);
        queue_cv_.wait(lk, [this]() { return quit_ || !fns_.empty(); });
        if (quit_ && fns_.empty()) {
          return;
        }
        fn = std::move(fns_.front());
        fns_.pop();
      }
      fn();
    }
  }

  std::mutex queue_mu_;
  std::condition_variable queue_cv_;
  std::queue<std::function<void()>> fns_;
  bool quit_ = false;

  std::atomic<bool> paused_{false};
  std::atomic<uint32_t> resume_count_{0};
  std::atomic<int> worker_delay_ms_{0};

  std::mutex resume_mu_;
  std::condition_variable resume_cv_;
  bool resume_event_signaled_ = false;

  std::mutex cp_mu_;
  std::condition_variable cp_cv_;
  bool worker_parked_ = false;
  uint32_t parked_resume_count_ = 0;
  std::atomic<uint32_t> on_resume_count_{0};

  std::thread worker_;
};

void TestDriverClassificationGuardD9() {
  // Arm Mali proprietary must be classified as proprietary (gets A7 workaround).
  const auto mali_prop = ClassifyVulkanDriver(
      kVendorIdArm, kVkDriverIdArmProprietary, "ARM Proprietary", "r44p1");
  EXPECT_TRUE(mali_prop.is_arm_proprietary);
  EXPECT_FALSE(mali_prop.is_panvk);

  // Mesa PanVK (even on Mali hardware / malisx2 kbase wrapper) MUST NOT be
  // classified as Arm proprietary (Guard D9).
  const auto panvk = ClassifyVulkanDriver(
      kVendorIdArm, kVkDriverIdMesaPanvk, "panvk", "Mesa 25.0");
  EXPECT_FALSE(panvk.is_arm_proprietary);
  EXPECT_TRUE(panvk.is_panvk);

  const auto malisx2 = ClassifyVulkanDriver(
      kVendorIdArm, 0u, "malisx2", "Mesa PanVK kbase");
  EXPECT_FALSE(malisx2.is_arm_proprietary);
  EXPECT_TRUE(malisx2.is_panvk);
  EXPECT_TRUE(malisx2.is_malisx2);

  // Turnip is neither Arm proprietary nor Qualcomm proprietary.
  const auto turnip = ClassifyVulkanDriver(
      kVendorIdQualcomm, kVkDriverIdMesaTurnip, "turnip", "Mesa 25.0");
  EXPECT_FALSE(turnip.is_arm_proprietary);
  EXPECT_FALSE(turnip.is_qualcomm_proprietary);
}

void TestHeldSignalsInterruptInclusionB9() {
  // Unrelated memory write followed by a held interrupt followed by another
  // unrelated memory write -> must await through index 2 (the interrupt!).
  std::vector<HeldSignalModel> q = {
      {1u, 0x00100000u},
      {0u, 0x00000000u},  // interrupt
      {1u, 0x00200000u},
  };
  EXPECT_EQ(ComputeHeldSignalsToAwait(q, 0x00300000u), size_t(2));

  // Matching address after interrupt awaits through the matching write (3).
  EXPECT_EQ(ComputeHeldSignalsToAwait(q, 0x00200000u), size_t(3));

  // Only unrelated memory writes (no interrupts) -> await 0.
  std::vector<HeldSignalModel> q_no_irq = {
      {1u, 0x00100000u},
      {1u, 0x00200000u},
  };
  EXPECT_EQ(ComputeHeldSignalsToAwait(q_no_irq, 0x00300000u), size_t(0));
}

void TestBoundedPauseAndStrictCheckpointB15() {
  MockCommandProcessorPause cp;

  // 1) Fast worker: Pause succeeds and strict checkpoint succeeds immediately.
  cp.SetWorkerDelay(std::chrono::milliseconds(0));
  EXPECT_TRUE(cp.Pause(std::chrono::milliseconds(200)));
  EXPECT_TRUE(
      cp.WaitForWorkerParkedForCheckpoint(std::chrono::milliseconds(200)));
  cp.Resume();
  EXPECT_FALSE(
      cp.WaitForWorkerParkedForCheckpoint(std::chrono::milliseconds(10)));

  // 2) Slow worker: Pause times out cleanly without UAF on shared_ptr<Fence>;
  //    early Resume prevents the late lambda from staying parked forever.
  cp.SetWorkerDelay(std::chrono::milliseconds(80));
  EXPECT_FALSE(cp.Pause(std::chrono::milliseconds(10)));
  // Checkpoint with short timeout fails while worker is still busy.
  EXPECT_FALSE(
      cp.WaitForWorkerParkedForCheckpoint(std::chrono::milliseconds(5)));
  // Resume before worker finishes delay -> late lambda sees resume_count
  // changed, signals its live shared_ptr<Fence>, and exits without parking.
  cp.Resume();
  std::this_thread::sleep_for(std::chrono::milliseconds(120));

  // 3) Next Pause/Resume works cleanly after a timed-out pause + early resume.
  cp.SetWorkerDelay(std::chrono::milliseconds(0));
  EXPECT_TRUE(cp.Pause(std::chrono::milliseconds(200)));
  EXPECT_TRUE(
      cp.WaitForWorkerParkedForCheckpoint(std::chrono::milliseconds(200)));
  cp.Resume();

  // 4) P1-10 TSan stress: rapid Pause -> WaitForWorkerParkedForCheckpoint ->
  //    verify worker stays parked (OnResume never runs while paused!) -> Resume
  //    plus rapid Pause/Resume storm (eliminates Race A and Race B).
  for (int iter = 0; iter < 250; ++iter) {
    cp.SetWorkerDelay(std::chrono::milliseconds(0));
    EXPECT_TRUE(cp.Pause(std::chrono::milliseconds(500)));
    EXPECT_TRUE(
        cp.WaitForWorkerParkedForCheckpoint(std::chrono::milliseconds(500)));
    const uint32_t resumes_before = cp.on_resume_count();
    std::this_thread::yield();
    // Worker must NOT have exited park / called OnResume() while checkpoint
    // holds the pause!
    EXPECT_EQ(cp.on_resume_count(), resumes_before);
    cp.Resume();
  }

  // Concurrent Pause / Resume / WaitForWorkerParkedForCheckpoint storm.
  {
    std::atomic<bool> stop_storm{false};
    std::thread p_thr([&]() {
      for (int i = 0; i < 200; ++i) {
        cp.Pause(std::chrono::milliseconds(50));
        if ((i & 3) == 0) {
          cp.WaitForWorkerParkedForCheckpoint(std::chrono::milliseconds(20));
        }
        cp.Resume();
      }
      stop_storm.store(true, std::memory_order_release);
    });
    std::thread r_thr([&]() {
      while (!stop_storm.load(std::memory_order_acquire)) {
        cp.Pause(std::chrono::milliseconds(5));
        cp.Resume();
      }
    });
    p_thr.join();
    r_thr.join();
    cp.Resume();
    // After the storm settles, a clean Pause + strict checkpoint must succeed.
    EXPECT_TRUE(cp.Pause(std::chrono::milliseconds(500)));
    EXPECT_TRUE(
        cp.WaitForWorkerParkedForCheckpoint(std::chrono::milliseconds(500)));
    const uint32_t resumes_before = cp.on_resume_count();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    EXPECT_EQ(cp.on_resume_count(), resumes_before);
    cp.Resume();
  }
}

void TestSourceContracts(const std::filesystem::path& cpp_root) {
  const auto xenia = cpp_root / "xenia/src/xenia";

  // A7: ClipDistance/CullDistance drop in guest_spirv_shader_cache.cc
  const std::string gsc =
      ReadFile(xenia / "gpu/guest_spirv_shader_cache.cc");
  EXPECT_TRUE(gsc.find("translator_features.clip_distance") != std::string::npos);
  EXPECT_TRUE(gsc.find("translator_features.cull_distance") != std::string::npos);
  EXPECT_TRUE(gsc.find("modification.vertex.vertex_kill_and = 0;") !=
              std::string::npos);

  // A7: Mali proprietary fullDrawIndexUint32 drop via is_arm_proprietary (D9)
  const std::string vdev = ReadFile(xenia / "ui/vulkan/vulkan_device.cc");
  EXPECT_TRUE(vdev.find("vulkan_mali_32bit_index_indirection") !=
              std::string::npos);
  EXPECT_TRUE(vdev.find("is_arm_proprietary") != std::string::npos);
  EXPECT_TRUE(vdev.find("/dev/mali0") == std::string::npos);

  // A7: Tessellation VS shaders & xenos_draw.glsli SSBO XeGuestIndexRaw
  const std::string draw_glsli =
      ReadFile(xenia / "gpu/shaders/xenos_draw.glsli");
  EXPECT_TRUE(draw_glsli.find("layout(offset = 0) uint xe_flags;") !=
              std::string::npos);
  EXPECT_TRUE(
      draw_glsli.find("layout(offset = 4) uint xe_vertex_index_load_address;") !=
      std::string::npos);
  for (const char* vs_name :
       {"gpu/shaders/tessellation_adaptive.vs.glsl",
        "gpu/shaders/tessellation_indexed.vs.glsl"}) {
    const std::string vs = ReadFile(xenia / vs_name);
    EXPECT_TRUE(vs.find("uint XeGuestIndexRaw()") != std::string::npos);
    EXPECT_TRUE(vs.find("XeSharedMemory") != std::string::npos);
    EXPECT_TRUE(vs.find("XeEndianSwap32(XeGuestIndexRaw()") !=
                std::string::npos);
  }

  // A7: draw_util.cc kNever z_write_enable = 0
  const std::string draw_util = ReadFile(xenia / "gpu/draw_util.cc");
  EXPECT_TRUE(draw_util.find("depthcontrol.zfunc == xenos::CompareFunction::kNever") !=
              std::string::npos);
  EXPECT_TRUE(draw_util.find("depthcontrol.z_write_enable = 0;") !=
              std::string::npos);

  // A7: vulkan_pipeline_cache.cc static stencil masks 0xFF
  const std::string vpc =
      ReadFile(xenia / "gpu/vulkan/vulkan_pipeline_cache.cc");
  EXPECT_TRUE(vpc.find("depth_stencil_state.front.compareMask = 0xFF;") !=
              std::string::npos);
  EXPECT_TRUE(vpc.find("depth_stencil_state.back.writeMask = 0xFF;") !=
              std::string::npos);

  // A7: vulkan_command_processor.cc use_interpreter + domain shader 32-bit DMA
  const std::string vcp =
      ReadFile(xenia / "gpu/vulkan/vulkan_command_processor.cc");
  EXPECT_TRUE(vcp.find("Shader::IsHostVertexShaderTypeDomain(") !=
              std::string::npos);

  // B8 / P1-11: VulkanPresenter::ReinitializeAcquireSemaphore + LogFaultInfo +
  // vkDeviceWaitIdle sync before destroy + return-value check ->
  // kGpuLostResponsible + VK_NULL_HANDLE guard before vkAcquireNextImageKHR.
  const std::string vp_h = ReadFile(xenia / "ui/vulkan/vulkan_presenter.h");
  const std::string vp_cc = ReadFile(xenia / "ui/vulkan/vulkan_presenter.cc");
  EXPECT_TRUE(vp_h.find("ReinitializeAcquireSemaphore()") != std::string::npos);
  EXPECT_TRUE(vp_cc.find("Submission::ReinitializeAcquireSemaphore()") !=
              std::string::npos);
  EXPECT_TRUE(vp_cc.find("->ReinitializeAcquireSemaphore();") !=
              std::string::npos);
  EXPECT_TRUE(vp_cc.find("vulkan_device()->LogFaultInfo();") !=
              std::string::npos);
  {
    const auto reinit_pos =
        vp_cc.find("Submission::ReinitializeAcquireSemaphore()");
    EXPECT_TRUE(reinit_pos != std::string::npos);
    if (reinit_pos != std::string::npos) {
      const std::string reinit_body = vp_cc.substr(reinit_pos, 1600);
      const auto wait_pos = reinit_body.find("vkDeviceWaitIdle(device)");
      const auto destroy_pos =
          reinit_body.find("vkDestroySemaphore(device, acquire_semaphore_");
      EXPECT_TRUE(wait_pos != std::string::npos);
      EXPECT_TRUE(destroy_pos != std::string::npos);
      EXPECT_TRUE(wait_pos < destroy_pos);
    }
    const auto acq_pos = vp_cc.find("dfn.vkAcquireNextImageKHR(");
    EXPECT_TRUE(acq_pos != std::string::npos);
    if (acq_pos != std::string::npos) {
      const size_t window_start = acq_pos > 900 ? acq_pos - 900 : 0;
      const std::string pre_acq =
          vp_cc.substr(window_start, acq_pos - window_start);
      EXPECT_TRUE(pre_acq.find("if (acquire_semaphore == VK_NULL_HANDLE)") !=
                  std::string::npos);
      EXPECT_TRUE(pre_acq.find("paint_submission.ReinitializeAcquireSemaphore()") !=
                  std::string::npos);
      EXPECT_TRUE(pre_acq.find("PaintResult::kGpuLostResponsible") !=
                  std::string::npos);
    }
    const auto submit_reinit_pos =
        vp_cc.find("->ReinitializeAcquireSemaphore();");
    EXPECT_TRUE(submit_reinit_pos != std::string::npos);
    if (submit_reinit_pos != std::string::npos) {
      const std::string post_reinit = vp_cc.substr(submit_reinit_pos, 320);
      EXPECT_TRUE(post_reinit.find("if (!acquire_semaphore_reinitialized)") !=
                  std::string::npos);
      EXPECT_TRUE(post_reinit.find("return PaintResult::kGpuLostResponsible;") !=
                  std::string::npos);
    }
  }

  // B9: AwaitHeldSignalsWriting includes !signal.destination
  const std::string cp_cc = ReadFile(xenia / "gpu/command_processor.cc");
  EXPECT_TRUE(cp_cc.find("if (!signal.destination ||") != std::string::npos);

  // B10: CMakeLists.txt watches gpu/shaders/*
  const std::string cmake = ReadFile(cpp_root / "CMakeLists.txt");
  EXPECT_TRUE(cmake.find("${_xe_shader_root}/gpu/shaders/*.glsl") !=
              std::string::npos);
  EXPECT_TRUE(cmake.find("${_xe_shader_root}/gpu/shaders/*.glsli") !=
              std::string::npos);

  // B15 / P1-10: CommandProcessor::Pause shared_ptr<Fence> + WaitFor + strict
  // XSAV wait with parked_resume_count_ linearized under pause_checkpoint_mutex_.
  const std::string cp_h = ReadFile(xenia / "gpu/command_processor.h");
  EXPECT_TRUE(cp_h.find("uint32_t parked_resume_count_ = 0;") !=
              std::string::npos);
  EXPECT_TRUE(cp_cc.find("std::make_shared<threading::Fence>()") !=
              std::string::npos);
  EXPECT_TRUE(cp_cc.find("fence->WaitFor(std::chrono::milliseconds(1000))") !=
              std::string::npos);
  EXPECT_TRUE(cp_cc.find("CommandProcessor::WaitForWorkerParkedForCheckpoint(") !=
              std::string::npos);
  EXPECT_TRUE(cp_cc.find("parked_resume_count_ = resume_count;") !=
              std::string::npos);
  EXPECT_TRUE(cp_cc.find("parked_resume_count_ == expected_resume_count") !=
              std::string::npos);
  const std::string emu_cc = ReadFile(xenia / "emulator.cc");
  EXPECT_TRUE(
      emu_cc.find("graphics_system_->WaitForWorkerParkedForCheckpoint(") !=
      std::string::npos);
}

// ============================================================================
// P1-11 / B8: Acquire-semaphore recovery state-machine regression test
// ============================================================================
void TestAcquireSemaphoreRecoveryP111() {
  enum class PaintResultSim { kOk, kConnectionOutdated, kGpuLostResponsible };
  struct SubmissionSim {
    uint64_t acquire_sem = 1u;
    uint64_t next_id = 2u;
    int wait_idle_calls = 0;
    int destroy_calls = 0;
    bool fail_create = false;

    bool ReinitializeAcquireSemaphore() {
      if (acquire_sem != 0u) {
        ++wait_idle_calls;
        EXPECT_TRUE(wait_idle_calls > destroy_calls);
        ++destroy_calls;
        acquire_sem = 0u;
      }
      if (fail_create) {
        acquire_sem = 0u;
        return false;
      }
      acquire_sem = next_id++;
      return true;
    }
  };

  auto on_submit_failure = [](SubmissionSim& sub) -> PaintResultSim {
    if (!sub.ReinitializeAcquireSemaphore()) {
      return PaintResultSim::kGpuLostResponsible;
    }
    return PaintResultSim::kConnectionOutdated;
  };
  auto prepare_acquire = [](SubmissionSim& sub,
                            uint64_t& out_sem) -> PaintResultSim {
    if (sub.acquire_sem == 0u) {
      if (!sub.ReinitializeAcquireSemaphore()) {
        out_sem = 0u;
        return PaintResultSim::kGpuLostResponsible;
      }
    }
    out_sem = sub.acquire_sem;
    return PaintResultSim::kOk;
  };

  // Case 1: Submit failure + successful recreate -> waits idle before destroy,
  // allocates fresh semaphore, returns kConnectionOutdated.
  {
    SubmissionSim sub;
    EXPECT_TRUE(on_submit_failure(sub) == PaintResultSim::kConnectionOutdated);
    EXPECT_TRUE(sub.wait_idle_calls == 1);
    EXPECT_TRUE(sub.destroy_calls == 1);
    EXPECT_TRUE(sub.acquire_sem == 2u);
  }
  // Case 2: Submit failure + vkCreateSemaphore failure -> MUST escalate to
  // kGpuLostResponsible (never leave VK_NULL_HANDLE on kConnectionOutdated).
  {
    SubmissionSim sub;
    sub.fail_create = true;
    EXPECT_TRUE(on_submit_failure(sub) == PaintResultSim::kGpuLostResponsible);
    EXPECT_TRUE(sub.wait_idle_calls == 1);
    EXPECT_TRUE(sub.destroy_calls == 1);
    EXPECT_TRUE(sub.acquire_sem == 0u);
    // Even if reused later, pre-acquire guard refuses VK_NULL_HANDLE.
    uint64_t sem = 99u;
    EXPECT_TRUE(prepare_acquire(sub, sem) ==
                PaintResultSim::kGpuLostResponsible);
    EXPECT_TRUE(sem == 0u);
    // Once device creation recovers, pre-acquire guard heals transparently.
    sub.fail_create = false;
    EXPECT_TRUE(prepare_acquire(sub, sem) == PaintResultSim::kOk);
    EXPECT_TRUE(sem != 0u);
  }
}

}  // namespace

int main(int argc, char** argv) {
  TestDriverClassificationGuardD9();
  TestHeldSignalsInterruptInclusionB9();
  TestBoundedPauseAndStrictCheckpointB15();
  TestAcquireSemaphoreRecoveryP111();
  if (argc > 1) {
    TestSourceContracts(std::filesystem::path(argv[1]));
  }
  if (g_failures != 0) {
    std::fprintf(stderr, "xenolith_mali_stability_cp_test: %d FAILURE(S)\n",
                 g_failures);
    return 1;
  }
  std::printf("xenolith_mali_stability_cp_test: ALL TESTS PASSED\n");
  return 0;
}
