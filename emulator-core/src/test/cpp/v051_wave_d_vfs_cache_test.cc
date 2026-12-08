#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#include "vfs_cache_policy.h"

namespace {

using xendroid::vfs_cache::BuildTitleCachePaths;
using xendroid::vfs_cache::EnforceVfsCacheQuota;
using xendroid::vfs_cache::EnsureCachePartitionDirs;
using xendroid::vfs_cache::EvaluateMountCachePolicy;
using xendroid::vfs_cache::FormatTitleIdHex;
using xendroid::vfs_cache::IsValidTitleIdDirName;
using xendroid::vfs_cache::kDefaultCachePartitionMaxMb;
using xendroid::vfs_cache::kMinAutoMountCacheFreeBytes;
using xendroid::vfs_cache::QueryAvailableSpaceBytes;
using xendroid::vfs_cache::ResolveCacheTitleId;

struct ScopedTempDir {
  std::filesystem::path path;
  explicit ScopedTempDir(const std::string& tag) {
    const auto now_ticks =
        std::chrono::steady_clock::now().time_since_epoch().count();
    path = std::filesystem::temp_directory_path() /
           (tag + "_" + std::to_string(now_ticks));
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
    std::filesystem::create_directories(path, ec);
    assert(!ec);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

void WriteSizedFile(const std::filesystem::path& file_path, size_t size_bytes,
                    std::filesystem::file_time_type mtime) {
  std::error_code ec;
  std::filesystem::create_directories(file_path.parent_path(), ec);
  assert(!ec);
  {
    std::ofstream out(file_path, std::ios::binary | std::ios::trunc);
    assert(out.good());
    std::string payload(size_bytes, 'X');
    out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    assert(out.good());
  }
  std::filesystem::last_write_time(file_path, mtime, ec);
  assert(!ec);
}

std::string ReadTextFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  assert(in.good());
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void TestTitleIdFormattingAndValidation() {
  assert(FormatTitleIdHex(0x545407F2u) == "545407F2");
  assert(FormatTitleIdHex(0x00000000u) == "00000000");
  assert(FormatTitleIdHex(0x00ABCDEFu) == "00ABCDEF");

  // P1-9: ResolveCacheTitleId preserves target title ID or falls back to
  // pre-Shutdown prev_title_id so RelaunchTitle/ResetTitle never drop to 0.
  static_assert(ResolveCacheTitleId(0x555307D4u, 0x545407F2u) == 0x555307D4u);
  static_assert(ResolveCacheTitleId(0u, 0x545407F2u) == 0x545407F2u);
  static_assert(ResolveCacheTitleId(0u, 0u) == 0u);
  assert(ResolveCacheTitleId(0x584114C6u, 0x4D5307F1u) == 0x584114C6u);
  assert(ResolveCacheTitleId(0u, 0x4D5307F1u) == 0x4D5307F1u);

  assert(IsValidTitleIdDirName("545407F2"));
  assert(IsValidTitleIdDirName("4d5307f1"));
  assert(!IsValidTitleIdDirName(""));
  assert(!IsValidTitleIdDirName("545407F"));
  assert(!IsValidTitleIdDirName("545407F20"));
  assert(!IsValidTitleIdDirName("545407FZ"));
  assert(!IsValidTitleIdDirName(".."));
  assert(!IsValidTitleIdDirName("../12345"));
  assert(!IsValidTitleIdDirName("keep_dir"));
}

void TestFreeSpacePolicyGuard() {
  static_assert(kMinAutoMountCacheFreeBytes ==
                uint64_t(6) * 1024ULL * 1024ULL * 1024ULL);
  static_assert(kDefaultCachePartitionMaxMb == 4096u);

  // Explicit mount_cache = true always mounts regardless of disk space.
  {
    const auto d = EvaluateMountCachePolicy(true, false, true, 1024ULL);
    assert(d.should_mount);
    assert(!d.auto_enabled);
    assert(!d.blocked_low_disk_space);
  }
  {
    const auto d = EvaluateMountCachePolicy(true, false, false, 0ULL);
    assert(d.should_mount);
    assert(!d.auto_enabled);
  }

  // Explicit mount_cache = false never auto-mounts even with plenty of space.
  {
    const auto d = EvaluateMountCachePolicy(
        false, true, true, uint64_t(50) * 1024ULL * 1024ULL * 1024ULL);
    assert(!d.should_mount);
    assert(!d.auto_enabled);
    assert(!d.blocked_low_disk_space);
  }

  // Default (not explicitly disabled) below 6 GiB -> blocked.
  {
    const auto d = EvaluateMountCachePolicy(
        false, false, true, kMinAutoMountCacheFreeBytes - 1ULL);
    assert(!d.should_mount);
    assert(!d.auto_enabled);
    assert(d.blocked_low_disk_space);
  }

  // Default (not explicitly disabled) with failed space query -> blocked.
  {
    const auto d = EvaluateMountCachePolicy(false, false, false,
                                            kMinAutoMountCacheFreeBytes * 2ULL);
    assert(!d.should_mount);
    assert(!d.auto_enabled);
    assert(d.blocked_low_disk_space);
  }

  // Default (not explicitly disabled) at exactly 6 GiB -> auto-enabled.
  {
    const auto d = EvaluateMountCachePolicy(false, false, true,
                                            kMinAutoMountCacheFreeBytes);
    assert(d.should_mount);
    assert(d.auto_enabled);
    assert(!d.blocked_low_disk_space);
  }
}

void TestCreateDirectoriesAndSpaceQuery() {
  ScopedTempDir temp("xendroid_bug23_dirs");
  const auto cache_root = temp.path / "cache_root";
  const auto paths = BuildTitleCachePaths(cache_root, 0x545407F2u);

  assert(paths.title_dir_name == "545407F2");
  assert(paths.vfs_cache_root == cache_root / "vfs_cache");
  assert(paths.title_dir == cache_root / "vfs_cache" / "545407F2");
  assert(paths.cache0_dir == paths.title_dir / "cache0");
  assert(paths.cache1_dir == paths.title_dir / "cache1");

  // QueryAvailableSpaceBytes walks up to existing ancestor before cache_root
  // exists on disk.
  uint64_t avail_bytes = 0;
  std::error_code space_ec;
  assert(QueryAvailableSpaceBytes(cache_root / "nested" / "not_yet_created",
                                  avail_bytes, space_ec));
  assert(!space_ec);

  // Empty path fails cleanly.
  assert(!QueryAvailableSpaceBytes(std::filesystem::path(), avail_bytes,
                                   space_ec));
  assert(space_ec);

  // EnsureCachePartitionDirs creates both cache0 and cache1 cleanly.
  std::error_code dir_ec;
  assert(EnsureCachePartitionDirs(paths, dir_ec));
  assert(!dir_ec);
  assert(std::filesystem::is_directory(paths.cache0_dir));
  assert(std::filesystem::is_directory(paths.cache1_dir));

  // Idempotent when directories already exist.
  assert(EnsureCachePartitionDirs(paths, dir_ec));
  assert(!dir_ec);

  // Fails cleanly when a regular file occupies cache0 path.
  const auto blocked_paths = BuildTitleCachePaths(cache_root, 0x11223344u);
  WriteSizedFile(blocked_paths.cache0_dir, 16,
                 std::filesystem::file_time_type::clock::now());
  assert(!EnsureCachePartitionDirs(blocked_paths, dir_ec));
  assert(dir_ec);
}

void TestLruQuotaEvictionPreservesCurrentAndOutside() {
  ScopedTempDir temp("xendroid_bug23_lru");
  const auto cache_root = temp.path / "cache";
  const auto vfs_root = cache_root / "vfs_cache";
  const auto outside_file = temp.path / "outside_important.bin";
  const auto non_title_file = vfs_root / "notes.txt";
  const auto non_title_dir_file = vfs_root / "shader_misc" / "blob.bin";

  const auto now = std::filesystem::file_time_type::clock::now();
  const auto t_oldest = now - std::chrono::seconds(400);
  const auto t_second = now - std::chrono::seconds(300);
  const auto t_current = now - std::chrono::seconds(200);
  const auto t_newest = now - std::chrono::seconds(50);

  auto make_title = [&](const std::string& tid, size_t c0_bytes,
                        size_t c1_bytes,
                        std::filesystem::file_time_type mtime) {
    const auto tdir = vfs_root / tid;
    WriteSizedFile(tdir / "cache0" / "stream0.bin", c0_bytes, mtime);
    WriteSizedFile(tdir / "cache1" / "stream1.bin", c1_bytes, mtime);
    std::error_code ec;
    std::filesystem::last_write_time(tdir / "cache0", mtime, ec);
    std::filesystem::last_write_time(tdir / "cache1", mtime, ec);
    std::filesystem::last_write_time(tdir, mtime, ec);
  };

  WriteSizedFile(outside_file, 4096, t_oldest);
  WriteSizedFile(non_title_file, 4096, t_oldest);
  WriteSizedFile(non_title_dir_file, 4096, t_oldest);

  // 4 titles x 2000 bytes = 8000 bytes total across valid title dirs.
  make_title("415607D2", 1200, 800, t_oldest);
  make_title("4D5307F1", 1000, 1000, t_second);
  make_title("545407F2", 1500, 500, t_current);  // Current title (GTA IV)
  make_title("53450839", 1000, 1000, t_newest);  // Newest title (RoF)

  // Quota disabled (0) -> no evictions.
  {
    const auto r = EnforceVfsCacheQuota(vfs_root, "545407F2", 0);
    assert(r.evicted_titles.empty());
    assert(std::filesystem::exists(vfs_root / "415607D2"));
  }

  // Quota 4500 bytes -> must evict oldest (415607D2), then second (4D5307F1),
  // leaving 4000 bytes <= 4500 bytes.
  {
    const auto r = EnforceVfsCacheQuota(vfs_root, "545407F2", 4500);
    assert(r.total_bytes_before == 8000);
    assert(r.total_bytes_after == 4000);
    assert(r.bytes_freed == 4000);
    assert(r.error_count == 0);
    assert(r.evicted_titles.size() == 2);
    assert(r.evicted_titles[0] == "415607D2");
    assert(r.evicted_titles[1] == "4D5307F1");

    assert(!std::filesystem::exists(vfs_root / "415607D2"));
    assert(!std::filesystem::exists(vfs_root / "4D5307F1"));
    assert(std::filesystem::exists(vfs_root / "545407F2"));
    assert(std::filesystem::exists(vfs_root / "53450839"));
    // Non-title entries and outside files are strictly untouched.
    assert(std::filesystem::exists(outside_file));
    assert(std::filesystem::exists(non_title_file));
    assert(std::filesystem::exists(non_title_dir_file));
  }

  // Even when the current title is the oldest AND exceeds the quota alone, it
  // must NEVER be evicted; only the remaining other title (53450839) is removed.
  {
    const auto t_very_old = now - std::chrono::seconds(999);
    std::error_code ec;
    std::filesystem::last_write_time(
        vfs_root / "545407F2" / "cache0" / "stream0.bin", t_very_old, ec);
    std::filesystem::last_write_time(
        vfs_root / "545407F2" / "cache1" / "stream1.bin", t_very_old, ec);
    std::filesystem::last_write_time(vfs_root / "545407F2" / "cache0",
                                     t_very_old, ec);
    std::filesystem::last_write_time(vfs_root / "545407F2" / "cache1",
                                     t_very_old, ec);
    std::filesystem::last_write_time(vfs_root / "545407F2", t_very_old, ec);

    const auto r = EnforceVfsCacheQuota(vfs_root, "545407F2", 100);
    assert(r.total_bytes_before == 4000);
    assert(r.total_bytes_after == 2000);
    assert(r.bytes_freed == 2000);
    assert(r.evicted_titles.size() == 1);
    assert(r.evicted_titles[0] == "53450839");
    assert(!std::filesystem::exists(vfs_root / "53450839"));
    assert(std::filesystem::exists(vfs_root / "545407F2"));
    assert(std::filesystem::exists(outside_file));
    assert(std::filesystem::exists(non_title_file));
    assert(std::filesystem::exists(non_title_dir_file));
  }
}

void TestSourceContracts(const std::string& cpp_root) {
  const std::string emu_cpp = ReadTextFile(cpp_root + "/xendroid_emu.cpp");
  const std::string cvar_h =
      ReadTextFile(cpp_root + "/xenia/src/xenia/base/cvar.h");
  const std::string emu_cc =
      ReadTextFile(cpp_root + "/xenia/src/xenia/emulator.cc");
  const std::string default_toml =
      ReadTextFile(cpp_root + "/../assets/config/default_config.toml");

  assert(emu_cpp.find("#include \"vfs_cache_policy.h\"") != std::string::npos);
  assert(emu_cpp.find("cache_partition_max_mb, 4096,") != std::string::npos);
  assert(emu_cpp.find("boot_title_id_ = config::LoadGameConfigForFile(") !=
         std::string::npos);
  assert(emu_cpp.find("EvaluateMountCachePolicy(") != std::string::npos);
  assert(emu_cpp.find("EnforceVfsCacheQuota(") != std::string::npos);
  assert(emu_cpp.find("EnsureCachePartitionDirs(") != std::string::npos);
  // Ensure old unisolated storage_root()/cache0 mount is gone from Android app.
  assert(emu_cpp.find("emu->storage_root() / \"cache0\"") == std::string::npos);
  assert(emu_cpp.find("emu->storage_root() / \"cache1\"") == std::string::npos);

  assert(cvar_h.find("has_explicit_value()") != std::string::npos);
  const std::string emu_h =
      ReadTextFile(cpp_root + "/xenia/src/xenia/emulator.h");
  assert(emu_h.find("void MountStandardDrives(uint32_t cache_title_id = 0);") !=
         std::string::npos);
  assert(emu_cc.find("EnsureCachePartitionDirs(") != std::string::npos);
  assert(default_toml.find("cache_partition_max_mb = 4096") !=
         std::string::npos);

  // P1-8: default_config.toml MUST NOT set an uncommented `mount_cache = ...`
  // key, otherwise ConfigStore.openLiveSnapshot() sets has_explicit_value() =
  // true on every Android boot and kills the >= 6 GiB auto-mount policy.
  {
    std::istringstream toml_lines(default_toml);
    std::string line;
    while (std::getline(toml_lines, line)) {
      const size_t first = line.find_first_not_of(" \t\r\n");
      if (first == std::string::npos || line[first] == '#') {
        continue;
      }
      const std::string trimmed = line.substr(first);
      assert(trimmed.rfind("mount_cache", 0) != 0);
    }
  }

  // P1-9: RelaunchTitle and ResetTitle capture prev_title_id BEFORE Shutdown()
  // clears title_id_, pass it to MountStandardDrives(uint32_t), and
  // MountStandardDrives applies LRU quota eviction and mtime touch.
  {
    const size_t relaunch_pos = emu_cc.find("void Emulator::RelaunchTitle(");
    const size_t reset_pos = emu_cc.find("void Emulator::ResetTitle()");
    const size_t mount_pos =
        emu_cc.find("void Emulator::MountStandardDrives(uint32_t");
    assert(relaunch_pos != std::string::npos);
    assert(reset_pos != std::string::npos && reset_pos > relaunch_pos);
    assert(mount_pos != std::string::npos && mount_pos > reset_pos);

    const std::string relaunch_body =
        emu_cc.substr(relaunch_pos, reset_pos - relaunch_pos);
    const size_t r_prev = relaunch_body.find("prev_title_id = title_id_.value_or(0);");
    const size_t r_shut = relaunch_body.find("Shutdown();");
    assert(r_prev != std::string::npos && r_shut != std::string::npos &&
           r_prev < r_shut);
    assert(relaunch_body.find("MountStandardDrives(relaunch_cache_title_id);") !=
           std::string::npos);

    const std::string reset_body =
        emu_cc.substr(reset_pos, mount_pos - reset_pos);
    const size_t s_prev = reset_body.find("prev_title_id = title_id_.value_or(0);");
    const size_t s_shut = reset_body.find("Shutdown();");
    assert(s_prev != std::string::npos && s_shut != std::string::npos &&
           s_prev < s_shut);
    assert(reset_body.find("MountStandardDrives(reset_cache_title_id);") !=
           std::string::npos);

    const std::string mount_body = emu_cc.substr(mount_pos, 4500);
    assert(mount_body.find("ResolveCacheTitleId(cache_title_id") !=
           std::string::npos);
    assert(mount_body.find("EnforceVfsCacheQuota(") != std::string::npos);
    assert(mount_body.find("std::filesystem::last_write_time(") !=
           std::string::npos);
  }
}

}  // namespace

int main(int argc, char** argv) {
  TestTitleIdFormattingAndValidation();
  TestFreeSpacePolicyGuard();
  TestCreateDirectoriesAndSpaceQuery();
  TestLruQuotaEvictionPreservesCurrentAndOutside();
  if (argc > 1) {
    TestSourceContracts(argv[1]);
  }
  std::printf("v051_wave_d_vfs_cache_test: PASS\n");
  return 0;
}
