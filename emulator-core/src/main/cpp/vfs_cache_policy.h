/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENDROID_VFS_CACHE_POLICY_H_
#define XENDROID_VFS_CACHE_POLICY_H_

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace xendroid {
namespace vfs_cache {

// Free space threshold required before auto-enabling cache0:/cache1: when the
// user has not explicitly disabled mount_cache (BUG-23).
constexpr uint64_t kMinAutoMountCacheFreeBytes =
    uint64_t(6) * 1024ULL * 1024ULL * 1024ULL;  // 6 GiB

// Default total quota across per-title directories under cache_root/vfs_cache.
constexpr uint32_t kDefaultCachePartitionMaxMb = 4096u;

inline std::string FormatTitleIdHex(uint32_t title_id) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "%08X", title_id);
  return std::string(buf);
}

// Picks the first non-zero title ID for per-title VFS cache isolation during
// RelaunchTitle / ResetTitle (where Shutdown() clears Emulator::title_id_
// before MountStandardDrives() runs).
constexpr uint32_t ResolveCacheTitleId(uint32_t preferred_title_id,
                                       uint32_t fallback_title_id) noexcept {
  return preferred_title_id != 0 ? preferred_title_id : fallback_title_id;
}

// Strict 8-hex-digit title directory validator so quota eviction never touches
// arbitrary files, parent traversal names, or non-title directories.
inline bool IsValidTitleIdDirName(std::string_view name) {
  if (name.size() != 8) {
    return false;
  }
  for (char ch : name) {
    const unsigned char u = static_cast<unsigned char>(ch);
    const bool is_digit = (u >= '0' && u <= '9');
    const bool is_upper = (u >= 'A' && u <= 'F');
    const bool is_lower = (u >= 'a' && u <= 'f');
    if (!is_digit && !is_upper && !is_lower) {
      return false;
    }
  }
  return true;
}

inline bool EqualsIgnoreAsciiCase(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    const unsigned char ca = static_cast<unsigned char>(a[i]);
    const unsigned char cb = static_cast<unsigned char>(b[i]);
    if (std::toupper(ca) != std::toupper(cb)) {
      return false;
    }
  }
  return true;
}

struct VfsCachePaths {
  std::filesystem::path vfs_cache_root;
  std::string title_dir_name;
  std::filesystem::path title_dir;
  std::filesystem::path cache0_dir;
  std::filesystem::path cache1_dir;
};

inline VfsCachePaths BuildTitleCachePaths(
    const std::filesystem::path& cache_root, uint32_t title_id) {
  VfsCachePaths paths;
  paths.vfs_cache_root = cache_root / "vfs_cache";
  paths.title_dir_name = FormatTitleIdHex(title_id);
  paths.title_dir = paths.vfs_cache_root / paths.title_dir_name;
  paths.cache0_dir = paths.title_dir / "cache0";
  paths.cache1_dir = paths.title_dir / "cache1";
  return paths;
}

struct MountCacheDecision {
  bool should_mount = false;
  bool auto_enabled = false;
  bool blocked_low_disk_space = false;
  uint64_t available_bytes = 0;
};

// Decides whether cache0:/cache1: should be mounted:
// - cvar_mount_cache == true -> always mount (explicit opt-in).
// - cvar_mount_cache == false && explicitly_disabled == true -> never mount
//   (respects user/game/cmdline explicit disable).
// - cvar_mount_cache == false && explicitly_disabled == false -> auto-mount
//   only when available disk space is provably >= min_free_bytes (6 GiB).
constexpr MountCacheDecision EvaluateMountCachePolicy(
    bool cvar_mount_cache, bool explicitly_disabled, bool space_query_ok,
    uint64_t available_bytes,
    uint64_t min_free_bytes = kMinAutoMountCacheFreeBytes) {
  MountCacheDecision decision;
  decision.available_bytes = space_query_ok ? available_bytes : 0;
  if (cvar_mount_cache) {
    decision.should_mount = true;
    return decision;
  }
  if (explicitly_disabled) {
    return decision;
  }
  if (space_query_ok && available_bytes >= min_free_bytes) {
    decision.should_mount = true;
    decision.auto_enabled = true;
    return decision;
  }
  decision.blocked_low_disk_space = true;
  return decision;
}

// Queries available bytes for |path|, walking up to the nearest existing
// ancestor if |path| has not been created yet.
inline bool QueryAvailableSpaceBytes(const std::filesystem::path& path,
                                     uint64_t& available_bytes_out,
                                     std::error_code& ec_out) {
  available_bytes_out = 0;
  ec_out.clear();
  if (path.empty()) {
    ec_out = std::make_error_code(std::errc::invalid_argument);
    return false;
  }
  std::filesystem::path probe = path;
  std::error_code exists_ec;
  while (!probe.empty() && !std::filesystem::exists(probe, exists_ec)) {
    std::filesystem::path parent = probe.parent_path();
    if (parent.empty() || parent == probe) {
      break;
    }
    probe = std::move(parent);
    exists_ec.clear();
  }
  const std::filesystem::space_info info =
      std::filesystem::space(probe, ec_out);
  if (ec_out || info.available == static_cast<std::uintmax_t>(-1)) {
    if (!ec_out) {
      ec_out = std::make_error_code(std::errc::io_error);
    }
    return false;
  }
  available_bytes_out = static_cast<uint64_t>(info.available);
  return true;
}

// Ensures cache0 and cache1 directories exist before HostPathDevice::Initialize.
inline bool EnsureCachePartitionDirs(const VfsCachePaths& paths,
                                     std::error_code& ec_out) {
  ec_out.clear();
  if (paths.cache0_dir.empty() || paths.cache1_dir.empty()) {
    ec_out = std::make_error_code(std::errc::invalid_argument);
    return false;
  }
  std::filesystem::create_directories(paths.cache0_dir, ec_out);
  if (ec_out) {
    return false;
  }
  std::filesystem::create_directories(paths.cache1_dir, ec_out);
  if (ec_out) {
    return false;
  }
  if (!std::filesystem::is_directory(paths.cache0_dir, ec_out) || ec_out) {
    if (!ec_out) {
      ec_out = std::make_error_code(std::errc::not_a_directory);
    }
    return false;
  }
  if (!std::filesystem::is_directory(paths.cache1_dir, ec_out) || ec_out) {
    if (!ec_out) {
      ec_out = std::make_error_code(std::errc::not_a_directory);
    }
    return false;
  }
  return true;
}

inline void ComputeDirectoryTreeStats(
    const std::filesystem::path& dir, uint64_t& total_bytes_out,
    std::filesystem::file_time_type& latest_mtime_out) {
  total_bytes_out = 0;
  std::error_code ec;
  latest_mtime_out = std::filesystem::last_write_time(dir, ec);
  if (ec) {
    latest_mtime_out = std::filesystem::file_time_type::min();
  }
  std::error_code iter_ec;
  std::filesystem::recursive_directory_iterator it(
      dir, std::filesystem::directory_options::skip_permission_denied, iter_ec);
  const std::filesystem::recursive_directory_iterator end;
  for (; !iter_ec && it != end; it.increment(iter_ec)) {
    std::error_code stat_ec;
    const auto st = it->symlink_status(stat_ec);
    if (stat_ec || std::filesystem::is_symlink(st)) {
      continue;
    }
    std::error_code time_ec;
    const auto mtime = std::filesystem::last_write_time(it->path(), time_ec);
    if (!time_ec && mtime > latest_mtime_out) {
      latest_mtime_out = mtime;
    }
    if (std::filesystem::is_regular_file(st)) {
      std::error_code size_ec;
      const auto sz = std::filesystem::file_size(it->path(), size_ec);
      if (!size_ec && sz != static_cast<std::uintmax_t>(-1)) {
        total_bytes_out += static_cast<uint64_t>(sz);
      }
    }
  }
}

struct VfsCacheEvictionReport {
  uint64_t total_bytes_before = 0;
  uint64_t total_bytes_after = 0;
  uint64_t bytes_freed = 0;
  std::vector<std::string> evicted_titles;
  uint32_t error_count = 0;
};

// Enforces an LRU total-size quota across 8-hex-digit title directories
// strictly inside |vfs_cache_root|. Never removes |current_title_dir_name|,
// symlinks, non-title files/dirs, or anything outside |vfs_cache_root|.
inline VfsCacheEvictionReport EnforceVfsCacheQuota(
    const std::filesystem::path& vfs_cache_root,
    std::string_view current_title_dir_name, uint64_t max_bytes) {
  VfsCacheEvictionReport report;
  if (max_bytes == 0 || vfs_cache_root.empty()) {
    return report;
  }
  std::error_code root_ec;
  const auto root_status =
      std::filesystem::symlink_status(vfs_cache_root, root_ec);
  if (root_ec || std::filesystem::is_symlink(root_status) ||
      !std::filesystem::is_directory(root_status)) {
    return report;
  }

  struct TitleCacheEntry {
    std::string name;
    std::filesystem::path path;
    uint64_t size_bytes = 0;
    std::filesystem::file_time_type latest_mtime =
        std::filesystem::file_time_type::min();
  };

  std::vector<TitleCacheEntry> evictable;
  uint64_t total_bytes = 0;

  std::error_code iter_ec;
  std::filesystem::directory_iterator it(vfs_cache_root, iter_ec);
  const std::filesystem::directory_iterator end;
  for (; !iter_ec && it != end; it.increment(iter_ec)) {
    std::error_code stat_ec;
    const auto st = it->symlink_status(stat_ec);
    if (stat_ec || std::filesystem::is_symlink(st) ||
        !std::filesystem::is_directory(st)) {
      continue;
    }
    const std::filesystem::path entry_path = it->path();
    if (entry_path.parent_path() != vfs_cache_root) {
      continue;
    }
    const std::string name = entry_path.filename().string();
    if (!IsValidTitleIdDirName(name)) {
      continue;
    }
    uint64_t size_bytes = 0;
    std::filesystem::file_time_type latest_mtime;
    ComputeDirectoryTreeStats(entry_path, size_bytes, latest_mtime);
    total_bytes += size_bytes;
    if (!EqualsIgnoreAsciiCase(name, current_title_dir_name)) {
      evictable.push_back(
          TitleCacheEntry{name, entry_path, size_bytes, latest_mtime});
    }
  }

  report.total_bytes_before = total_bytes;
  if (total_bytes <= max_bytes || evictable.empty()) {
    report.total_bytes_after = total_bytes;
    return report;
  }

  std::sort(evictable.begin(), evictable.end(),
            [](const TitleCacheEntry& a, const TitleCacheEntry& b) {
              if (a.latest_mtime != b.latest_mtime) {
                return a.latest_mtime < b.latest_mtime;
              }
              return a.name < b.name;
            });

  for (const TitleCacheEntry& candidate : evictable) {
    if (total_bytes <= max_bytes) {
      break;
    }
    // Re-verify immediate containment and non-symlink right before removal.
    std::error_code check_ec;
    const auto st = std::filesystem::symlink_status(candidate.path, check_ec);
    if (check_ec || std::filesystem::is_symlink(st) ||
        !std::filesystem::is_directory(st) ||
        candidate.path.parent_path() != vfs_cache_root) {
      continue;
    }
    std::error_code rm_ec;
    std::filesystem::remove_all(candidate.path, rm_ec);
    if (rm_ec) {
      ++report.error_count;
      continue;
    }
    total_bytes =
        (total_bytes > candidate.size_bytes) ? (total_bytes - candidate.size_bytes) : 0;
    report.bytes_freed += candidate.size_bytes;
    report.evicted_titles.push_back(candidate.name);
  }

  report.total_bytes_after = total_bytes;
  return report;
}

}  // namespace vfs_cache
}  // namespace xendroid

#endif  // XENDROID_VFS_CACHE_POLICY_H_
