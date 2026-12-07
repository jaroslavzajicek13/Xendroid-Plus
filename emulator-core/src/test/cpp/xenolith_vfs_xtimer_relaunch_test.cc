// Host unit + TSan + source-contract test for Xenolith Lote 2 Items A5, B6,
// B7, and B11 (and Guards D5, D7, BUG-23 reconciliation):
// - A5 (all 5 cache0/cache1/XMountUtilityDrive fixes together):
//   1. XeKeysConsoleSignatureVerification (xboxkrnl_crypt.cc)
//   2. FILE_DIRECTORY_FILE on raw cache partition (virtual_file_system.cc, D5)
//   3. XexLoadImageHeaders security_offset guest relocation (xboxkrnl_modules.cc)
//   4. QueuesApc allowing apc_context == 0 for XAPI trampoline (xboxkrnl_io.cc)
//   5. NullDevice::SaveCacheHeader atomic .tmp + fflush + fsync + rename +
//      parent_dir fsync (null_device.cc, Guard D7)
// - B6: XTimer::RemoveApc returns object_ref<XThread> dropped outside
//   timer_lock_ + Initialize locks timer_lock_ (ABBA deadlock fix)
// - B7: Zero vd_system_command_buffer_id* in RegisterVideoExports +
//   CommandProcessor::WaitForWorkerReady(30s) in RelaunchTitle
// - B11: InstallContentPackageStandalone places kSavedGame under slot-0 save_xuid

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "xenia/base/byte_order.h"

namespace {

int g_failures = 0;

void Check(bool cond, const char* msg) {
  if (!cond) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    ++g_failures;
  }
}

std::string ReadAll(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) {
    std::fprintf(stderr, "FAIL: could not open %s\n", path.c_str());
    ++g_failures;
    return {};
  }
  std::ostringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

uint32_t LoadBe32(const uint8_t* p) {
  uint32_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return xe::byte_swap(v);
}

void StoreBe32(uint8_t* p, uint32_t v) {
  v = xe::byte_swap(v);
  std::memcpy(p, &v, sizeof(v));
}

// Mirrors XexLoadImageHeaders security_offset bounds check & guest relocation.
bool RelocateSecurityOffset(uint32_t header_guest_addr, uint32_t header_size,
                            std::vector<uint8_t>& hdr_bytes,
                            uint32_t& in_out_security_offset) {
  const uint32_t security_offset = in_out_security_offset;
  const uint32_t remaining =
      security_offset < header_size ? header_size - security_offset : 0;
  const uint32_t security_size =
      remaining >= 4 ? LoadBe32(hdr_bytes.data() + security_offset) : 0;
  if (security_size < 0x184 || security_size > remaining) {
    return false;
  }
  in_out_security_offset = header_guest_addr + security_offset;
  return true;
}

void TestXexSecurityOffsetRelocation() {
  std::vector<uint8_t> buf(0x1000, 0);
  // Valid security_offset = 0x400, security_size = 0x184.
  StoreBe32(buf.data() + 0x400, 0x184u);
  uint32_t sec_off = 0x400u;
  Check(RelocateSecurityOffset(0x82000000u, 0x1000u, buf, sec_off) &&
            sec_off == 0x82000400u,
        "valid security_offset converts to guest_address + security_offset");

  // Too small security_size (< 0x184) -> rejected.
  StoreBe32(buf.data() + 0x400, 0x183u);
  sec_off = 0x400u;
  Check(!RelocateSecurityOffset(0x82000000u, 0x1000u, buf, sec_off) &&
            sec_off == 0x400u,
        "security_size < 0x184 rejected");

  // security_size exceeds remaining buffer -> rejected.
  StoreBe32(buf.data() + 0x400, 0xC01u);
  sec_off = 0x400u;
  Check(!RelocateSecurityOffset(0x82000000u, 0x1000u, buf, sec_off),
        "security_size > remaining rejected");

  // security_offset >= header_size -> rejected without OOB read.
  sec_off = 0x1000u;
  Check(!RelocateSecurityOffset(0x82000000u, 0x1000u, buf, sec_off),
        "security_offset >= header_size rejected");

  // remaining < 4 -> rejected without OOB read.
  sec_off = 0xFFEu;
  Check(!RelocateSecurityOffset(0x82000000u, 0x1000u, buf, sec_off),
        "remaining < 4 rejected");
}

void TestQueuesApcSemantics() {
  auto queues_apc = [](uint32_t apc_routine) -> bool {
    return (apc_routine & ~1u) != 0;
  };
  Check(!queues_apc(0u), "QueuesApc(0) is false");
  Check(!queues_apc(1u), "QueuesApc(1) bit-0-only is false");
  Check(queues_apc(0x82012340u),
        "QueuesApc(0x82012340) is true even with apc_context == 0");
  Check(queues_apc(0x82012341u),
        "QueuesApc(XAPI trampoline with bit 0 set) is true with context == 0");
}

// Mirrors NullDevice::SaveCacheHeader Guard D7 atomic persistence pattern.
bool AtomicWriteWithSync(const std::filesystem::path& target_path,
                         const void* data, size_t size) {
  std::error_code ec;
  const auto parent = target_path.parent_path();
  if (!parent.empty()) {
    std::filesystem::create_directories(parent, ec);
  }
  auto temp_path = target_path;
  temp_path += ".tmp";

  FILE* f = std::fopen(temp_path.string().c_str(), "wb");
  if (!f) {
    return false;
  }
  const bool wrote = std::fwrite(data, 1, size, f) == size;
  const bool flushed = wrote && (std::fflush(f) == 0);
  bool synced = false;
  if (flushed) {
#if defined(_WIN32)
    int fd = _fileno(f);
    synced = (fd >= 0 && _commit(fd) == 0);
#else
    int fd = fileno(f);
    synced = (fd >= 0 && ::fsync(fd) == 0);
#endif
  }
  const bool closed = (std::fclose(f) == 0);
  if (!wrote || !flushed || !synced || !closed) {
    std::filesystem::remove(temp_path, ec);
    return false;
  }
  std::filesystem::rename(temp_path, target_path, ec);
  if (ec) {
    std::filesystem::remove(temp_path, ec);
    return false;
  }
#if !defined(_WIN32)
  if (!parent.empty()) {
    int dir_fd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY);
    if (dir_fd >= 0) {
      (void)::fsync(dir_fd);
      ::close(dir_fd);
    }
  }
#endif
  return true;
}

void TestAtomicHeaderDurability() {
  const auto ticks =
      std::chrono::steady_clock::now().time_since_epoch().count();
  const auto dir = std::filesystem::temp_directory_path() /
                   ("xenolith_d7_header_" + std::to_string(ticks));
  const auto header = dir / "Headers" / "555307D4.header";
  auto tmp = header;
  tmp += ".tmp";

  std::vector<uint8_t> v1(0x408, 0xA5);
  std::vector<uint8_t> v2(0x408, 0x3C);
  Check(AtomicWriteWithSync(header, v1.data(), v1.size()),
        "AtomicWriteWithSync v1 succeeds");
  Check(std::filesystem::exists(header) && !std::filesystem::exists(tmp),
        "v1 present with no leftover .tmp");
  Check(AtomicWriteWithSync(header, v2.data(), v2.size()),
        "AtomicWriteWithSync overwrites v1 atomically with v2");
  Check(!std::filesystem::exists(tmp), "overwrite leaves no .tmp");

  std::ifstream in(header, std::ios::binary);
  std::vector<uint8_t> got((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());
  Check(got == v2, "atomic header readback matches v2 exactly");

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

// B6 lock-order & TSan stress test: models XTimer::SetTimer / Cancel /
// Initialize / CancelAll where the final release of an XThread acquires the
// global lock (which CancelAll holds BEFORE timer_lock_). Dropping
// old_apc_thread outside timer_lock_ prevents ABBA deadlock under heavy
// concurrency.
void TestXTimerAbbaDeadlockPrevention() {
  // Mirrors Xenia's global_critical_region, which is a recursive_mutex.
  std::recursive_mutex global_lock;
  std::mutex live_timers_lock;
  std::atomic<int> threads_destroyed{0};

  struct MockThread {
    std::recursive_mutex* global_lock_ptr;
    std::atomic<int>* destroyed_counter;
    std::atomic<int> apc_removed{0};
    MockThread(std::recursive_mutex* gl, std::atomic<int>* dc)
        : global_lock_ptr(gl), destroyed_counter(dc) {}
    void RemoveOwnedApc() { apc_removed.fetch_add(1, std::memory_order_relaxed); }
    ~MockThread() {
      // Mirrors ~XThread releasing object table entry under global lock.
      std::lock_guard<std::recursive_mutex> g(*global_lock_ptr);
      destroyed_counter->fetch_add(1, std::memory_order_relaxed);
    }
  };

  struct MockTimer {
    std::mutex timer_lock;
    bool initialized = false;
    std::shared_ptr<MockThread> apc_thread;

    void Initialize() {
      std::lock_guard<std::mutex> lock(timer_lock);
      initialized = true;
    }

    std::shared_ptr<MockThread> RemoveApcLocked() {
      if (apc_thread) {
        apc_thread->RemoveOwnedApc();
      }
      return std::move(apc_thread);
    }

    void SetTimer(std::shared_ptr<MockThread> next_thread) {
      std::shared_ptr<MockThread> old_apc_thread;
      {
        std::lock_guard<std::mutex> lock(timer_lock);
        if (!initialized) {
          return;
        }
        old_apc_thread = RemoveApcLocked();
        apc_thread = std::move(next_thread);
      }
      // old_apc_thread drops here, OUTSIDE timer_lock.
    }

    void Cancel() {
      std::shared_ptr<MockThread> old_apc_thread;
      {
        std::lock_guard<std::mutex> lock(timer_lock);
        if (!initialized) {
          return;
        }
        old_apc_thread = RemoveApcLocked();
      }
      // old_apc_thread drops here, OUTSIDE timer_lock.
    }
  };

  std::vector<std::unique_ptr<MockTimer>> live_timers;
  std::atomic<bool> stop{false};

  // Pre-seed timers.
  for (int i = 0; i < 8; ++i) {
    auto t = std::make_unique<MockTimer>();
    t->Initialize();
    live_timers.push_back(std::move(t));
  }

  // Thread 1 & 2: SetTimer + Cancel (dropping last ref to MockThread -> takes
  // global_lock AFTER releasing timer_lock).
  auto worker = [&](int seed) {
    for (int iter = 0; iter < 500; ++iter) {
      auto th = std::make_shared<MockThread>(&global_lock, &threads_destroyed);
      MockTimer* t = nullptr;
      {
        std::lock_guard<std::mutex> lk(live_timers_lock);
        t = live_timers[static_cast<size_t>((iter + seed) % live_timers.size())]
                .get();
      }
      t->SetTimer(std::move(th));
      if ((iter & 3) == 0) {
        t->Cancel();
      }
    }
  };

  // Thread 3: CancelAll (acquires global_lock -> live_timers_lock ->
  // timer_lock, exact inverse order if old_apc_thread were dropped inside
  // timer_lock!).
  std::thread cancel_all_thread([&]() {
    while (!stop.load(std::memory_order_acquire)) {
      std::lock_guard<std::recursive_mutex> g(global_lock);
      std::lock_guard<std::mutex> lk(live_timers_lock);
      for (auto& t : live_timers) {
        t->Cancel();
      }
    }
  });

  // Thread 4: Initialize race check (mirrors Initialize locking timer_lock_).
  std::thread init_thread([&]() {
    for (int i = 0; i < 16; ++i) {
      auto t = std::make_unique<MockTimer>();
      MockTimer* raw = t.get();
      {
        std::lock_guard<std::mutex> lk(live_timers_lock);
        live_timers.push_back(std::move(t));
      }
      raw->Initialize();
    }
  });

  std::thread w1(worker, 0);
  std::thread w2(worker, 3);
  w1.join();
  w2.join();
  init_thread.join();
  stop.store(true, std::memory_order_release);
  cancel_all_thread.join();

  // Final cleanup of remaining timer references.
  for (auto& t : live_timers) {
    t->Cancel();
  }
  Check(threads_destroyed.load(std::memory_order_relaxed) == 1000,
        "all 1000 MockThread refs destroyed cleanly with 0 ABBA deadlock");
}

void TestSourceContracts(const std::string& cpp_root) {
  const std::string repo_root = cpp_root + "/../../../..";

  // A5 Item 1: XeKeysConsoleSignatureVerification in xboxkrnl_crypt.cc.
  std::string crypt_cc =
      ReadAll(cpp_root + "/xenia/src/xenia/kernel/xboxkrnl/xboxkrnl_crypt.cc");
  Check(crypt_cc.find("XeKeysConsoleSignatureVerification_entry") !=
            std::string::npos &&
            crypt_cc.find("DECLARE_XBOXKRNL_EXPORT1(XeKeysConsoleSignatureVerification") !=
                std::string::npos &&
            crypt_cc.find("FillConsoleCertificate") != std::string::npos,
        "A5.1: XeKeysConsoleSignatureVerification exported in xboxkrnl_crypt.cc");

  // A5 Item 2 + Guard D5: virtual_file_system.cc allows directory open of file
  // while keeping directory-as-non-directory rejection.
  std::string vfs_cc =
      ReadAll(cpp_root + "/xenia/src/xenia/vfs/virtual_file_system.cc");
  Check(vfs_cc.find("X_STATUS_NOT_A_DIRECTORY") == std::string::npos,
        "A5.2: virtual_file_system.cc allows FILE_DIRECTORY_FILE on raw cache partition");
  Check(vfs_cc.find("X_STATUS_FILE_IS_A_DIRECTORY") != std::string::npos,
        "Guard D5: virtual_file_system.cc keeps FILE_IS_A_DIRECTORY guard");

  // A5 Item 3: xboxkrnl_modules.cc security_offset relocation + 0x184 validation.
  std::string mod_cc =
      ReadAll(cpp_root + "/xenia/src/xenia/kernel/xboxkrnl/xboxkrnl_modules.cc");
  Check(mod_cc.find("security_size < 0x184 || security_size > remaining") !=
            std::string::npos &&
            mod_cc.find("header->security_offset = header.guest_address() + security_offset;") !=
                std::string::npos,
        "A5.3: xboxkrnl_modules.cc relocates security_offset with 0x184 guard");

  // A5 Item 4: xboxkrnl_io.cc QueuesApc allows apc_context == 0.
  std::string io_cc =
      ReadAll(cpp_root + "/xenia/src/xenia/kernel/xboxkrnl/xboxkrnl_io.cc");
  Check(io_cc.find("static bool QueuesApc(uint32_t apc_routine) { return apc_routine & ~1u; }") !=
            std::string::npos,
        "A5.4: xboxkrnl_io.cc QueuesApc allows apc_context == 0");

  // A5 Item 5 + Guard D7: null_device.cc atomic .tmp + fflush + fsync + rename + parent fsync.
  std::string null_cc =
      ReadAll(cpp_root + "/xenia/src/xenia/vfs/devices/null_device.cc");
  Check(null_cc.find("temp_path += \".tmp\";") != std::string::npos &&
            null_cc.find("std::fflush(file)") != std::string::npos &&
            null_cc.find("::fsync(fd)") != std::string::npos &&
            null_cc.find("std::filesystem::rename(temp_path, cache_header_path_, ec)") !=
                std::string::npos &&
            null_cc.find("::fsync(dir_fd)") != std::string::npos,
        "A5.5 / Guard D7: NullDevice::SaveCacheHeader uses .tmp+fflush+fsync+rename+parent fsync");

  // B6: XTimer RemoveApc drops old_apc_thread outside timer_lock_ + Initialize locks timer_lock_.
  std::string xtimer_h =
      ReadAll(cpp_root + "/xenia/src/xenia/kernel/xtimer.h");
  std::string xtimer_cc =
      ReadAll(cpp_root + "/xenia/src/xenia/kernel/xtimer.cc");
  Check(xtimer_h.find("object_ref<XThread> RemoveApc();") != std::string::npos,
        "B6: XTimer::RemoveApc returns object_ref<XThread>");
  Check(xtimer_cc.find("object_ref<XThread> old_apc_thread;") !=
            std::string::npos &&
            xtimer_cc.find("old_apc_thread = RemoveApc();") !=
                std::string::npos &&
            xtimer_cc.find("if (!timer_) {") != std::string::npos,
        "B6: XTimer drops old_apc_thread outside timer_lock_ and guards timer_");

  // B7: RegisterVideoExports zeros vd_system_command_buffer_id* + RelaunchTitle WaitForWorkerReady(30s).
  std::string video_cc =
      ReadAll(cpp_root + "/xenia/src/xenia/kernel/xboxkrnl/xboxkrnl_video.cc");
  Check(video_cc.find("vd_system_command_buffer_identifier_ = 0;") !=
            std::string::npos &&
            video_cc.find("vd_system_command_buffer_id_address_ = 0;") !=
                std::string::npos,
        "B7: RegisterVideoExports zeros vd_system_command_buffer_id*");

  std::string cp_h =
      ReadAll(cpp_root + "/xenia/src/xenia/gpu/command_processor.h");
  std::string cp_cc =
      ReadAll(cpp_root + "/xenia/src/xenia/gpu/command_processor.cc");
  std::string emu_cc = ReadAll(cpp_root + "/xenia/src/xenia/emulator.cc");
  Check(cp_h.find("bool WaitForWorkerReady(std::chrono::milliseconds timeout);") !=
            std::string::npos &&
            cp_h.find("worker_ready_event_") != std::string::npos,
        "B7: CommandProcessor declares WaitForWorkerReady + worker_ready_event_");
  Check(cp_cc.find("worker_ready_event_->Set();") != std::string::npos &&
            cp_cc.find("CommandProcessor::WaitForWorkerReady") !=
                std::string::npos,
        "B7: CommandProcessor signals worker_ready_event_ on setup completion");
  Check(emu_cc.find("WaitForWorkerReady(") != std::string::npos &&
            emu_cc.find("std::chrono::seconds(30)") != std::string::npos,
        "B7: Emulator::RelaunchTitle waits for CommandProcessor worker ready (30s)");
  Check(emu_cc.find("EvaluateMountCachePolicy(") != std::string::npos,
        "BUG-23 reconciliation: Emulator::MountStandardDrives honors EvaluateMountCachePolicy");

  // B11: STFS kSavedGame uses save_xuid across C++ & JNI.
  std::string install_cc =
      ReadAll(cpp_root + "/xenia/src/xenia/vfs/content_install_standalone.cc");
  std::string jni_cpp = ReadAll(cpp_root + "/emulator_xendroid.cpp");
  std::string emu_java =
      ReadAll(cpp_root + "/../java/xendroid/compose/Emulator.java");
  Check(install_cc.find("XContentType::kSavedGame") != std::string::npos &&
            install_cc.find("save_xuid") != std::string::npos,
        "B11: InstallContentPackageStandalone routes kSavedGame under save_xuid");
  Check(jni_cpp.find("\"(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)I\"") !=
            std::string::npos,
        "B11: JNI install_content carries 3-string signature with saveXuid");
  Check(emu_java.find("install_content(String srcPath, String contentRoot, String saveXuid)") !=
            std::string::npos,
        "B11: Emulator.java declares 3-arg install_content");
  (void)repo_root;
}

}  // namespace

int main(int argc, char** argv) {
  TestXexSecurityOffsetRelocation();
  TestQueuesApcSemantics();
  TestAtomicHeaderDurability();
  TestXTimerAbbaDeadlockPrevention();
  if (argc >= 2) {
    TestSourceContracts(argv[1]);
  }
  if (g_failures > 0) {
    std::fprintf(stderr, "xenolith_vfs_xtimer_relaunch_test: %d failure(s)\n",
                 g_failures);
    return 1;
  }
  std::printf("xenolith_vfs_xtimer_relaunch_test: PASS\n");
  return 0;
}
