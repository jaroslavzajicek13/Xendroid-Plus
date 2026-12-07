// Pure C++20 unit & source-contract tests for v0.5.1 Wave D resolve-dest fixes:
// - BUG-14: Depth (k_24_8 / k_24_8_FLOAT) -> k_8_8_8_8 resolve-dest promotion
//           gating and deterministic exact-format precedence in
//           GetResolveDestStorageViewForCompute (AC1 1D990000 / GTA IV 049E8000).

#include "xenia/gpu/vulkan/in_pass_resolve_logic.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace xe::gpu::vulkan::resolve_opts;

constexpr uint32_t kFmt8888 = 6u;
constexpr uint32_t kFmt24_8 = 22u;
constexpr uint32_t kFmt24_8Float = 23u;
constexpr uint32_t kFmt16_16 = 25u;

std::string ReadFileText(const std::string& path) {
  std::ifstream ifs(path);
  assert(ifs.is_open() && "Failed to open source file for contract test");
  std::ostringstream oss;
  oss << ifs.rdbuf();
  return oss.str();
}

void TestBug14PromotionFormatMatching() {
  // Exact matches always pass regardless of flag or existing exact depth tex.
  assert(MatchesResolveDestPromotionFormat(kFmt8888, kFmt8888, false, false,
                                           kFmt8888, kFmt24_8, kFmt24_8Float));
  assert(MatchesResolveDestPromotionFormat(kFmt24_8, kFmt24_8, false, true,
                                           kFmt8888, kFmt24_8, kFmt24_8Float));
  assert(MatchesResolveDestPromotionFormat(kFmt24_8Float, kFmt24_8Float, false,
                                           true, kFmt8888, kFmt24_8,
                                           kFmt24_8Float));

  // With flag disabled (default), depth -> k_8_8_8_8 is rejected.
  assert(!IsDepthTo8888ResolveAlias(false, kFmt8888, kFmt24_8, kFmt8888,
                                    kFmt24_8, kFmt24_8Float));
  assert(!IsDepthTo8888ResolveAlias(false, kFmt8888, kFmt24_8Float, kFmt8888,
                                    kFmt24_8, kFmt24_8Float));
  assert(!MatchesResolveDestPromotionFormat(kFmt8888, kFmt24_8, false, false,
                                            kFmt8888, kFmt24_8, kFmt24_8Float));
  assert(!MatchesResolveDestPromotionFormat(kFmt8888, kFmt24_8Float, false,
                                            false, kFmt8888, kFmt24_8,
                                            kFmt24_8Float));

  // With flag enabled and no exact depth promoted at the same base, both
  // k_24_8 and k_24_8_FLOAT promote k_8_8_8_8.
  assert(MatchesResolveDestPromotionFormat(kFmt8888, kFmt24_8, true, false,
                                           kFmt8888, kFmt24_8, kFmt24_8Float));
  assert(MatchesResolveDestPromotionFormat(kFmt8888, kFmt24_8Float, true, false,
                                           kFmt8888, kFmt24_8, kFmt24_8Float));

  // AC1 1D990000 / GTA IV 049E8000: if exact-format depth is already promoted
  // at the same base/pitch/endian, do not pointlessly promote k_8_8_8_8 via
  // the depth alias (it would never be selected while exact depth is alive).
  assert(!MatchesResolveDestPromotionFormat(kFmt8888, kFmt24_8Float, true, true,
                                            kFmt8888, kFmt24_8, kFmt24_8Float));
  assert(!MatchesResolveDestPromotionFormat(kFmt8888, kFmt24_8, true, true,
                                            kFmt8888, kFmt24_8, kFmt24_8Float));
  // An exact k_8_8_8_8 color resolve at the same base still promotes k_8_8_8_8.
  assert(MatchesResolveDestPromotionFormat(kFmt8888, kFmt8888, true, true,
                                           kFmt8888, kFmt24_8, kFmt24_8Float));

  // Non-depth resolves and reverse direction (k_8_8_8_8 -> depth) must reject.
  assert(!MatchesResolveDestPromotionFormat(kFmt8888, kFmt16_16, true, false,
                                            kFmt8888, kFmt24_8, kFmt24_8Float));
  assert(!MatchesResolveDestPromotionFormat(kFmt24_8Float, kFmt8888, true,
                                            false, kFmt8888, kFmt24_8,
                                            kFmt24_8Float));
  assert(!MatchesResolveDestPromotionFormat(kFmt24_8, kFmt24_8Float, true,
                                            false, kFmt8888, kFmt24_8,
                                            kFmt24_8Float));
}

void TestBug14ComputeLookupPrecedence() {
  struct Candidate {
    const char* name;
    uint32_t base;
    uint32_t size;
    uint32_t format;
  };
  auto select = [](const std::vector<Candidate>& cands, uint32_t resolve_base,
                   uint32_t resolve_fmt, bool is_depth,
                   bool depth_into_8888) -> const char* {
    const Candidate* best = nullptr;
    uint32_t best_base = 0;
    bool best_exact = false;
    for (const auto& c : cands) {
      if (resolve_base < c.base || resolve_base >= c.base + c.size) {
        continue;
      }
      const bool exact = (c.format == resolve_fmt);
      if (!exact && !(is_depth && depth_into_8888 && c.format == kFmt8888)) {
        continue;
      }
      if (ShouldPreferComputeResolveDestCandidate(best != nullptr, best_base,
                                                  best_exact, c.base, exact)) {
        best = &c;
        best_base = c.base;
        best_exact = exact;
      }
    }
    return best ? best->name : nullptr;
  };

  constexpr uint32_t kAc1Base = 0x1D990000u;
  constexpr uint32_t kAc1Size = 0x384000u;
  constexpr uint32_t kAc1Strip1 = kAc1Base + 0x1E0000u;

  // Both k_8_8_8_8 and k_24_8_FLOAT at 1D990000 in EITHER bucket order:
  // depth resolve MUST deterministically choose k_24_8_FLOAT.
  const std::vector<Candidate> order_alias_first = {
      {"tex_8888", kAc1Base, kAc1Size, kFmt8888},
      {"tex_d24f", kAc1Base, kAc1Size, kFmt24_8Float},
  };
  const std::vector<Candidate> order_exact_first = {
      {"tex_d24f", kAc1Base, kAc1Size, kFmt24_8Float},
      {"tex_8888", kAc1Base, kAc1Size, kFmt8888},
  };
  assert(std::string(select(order_alias_first, kAc1Base, kFmt24_8Float, true,
                            true)) == "tex_d24f");
  assert(std::string(select(order_exact_first, kAc1Base, kFmt24_8Float, true,
                            true)) == "tex_d24f");
  assert(std::string(select(order_alias_first, kAc1Strip1, kFmt24_8Float, true,
                            true)) == "tex_d24f");

  // Even if an aliased k_8_8_8_8 starts at strip 1 (+0x1E0000), strip 1 of a
  // k_24_8_FLOAT resolve must keep writing into the exact k_24_8_FLOAT texture.
  const std::vector<Candidate> strip_alias = {
      {"tex_d24f", kAc1Base, kAc1Size, kFmt24_8Float},
      {"tex_8888_strip1", kAc1Strip1, 0x1A4000u, kFmt8888},
  };
  assert(std::string(select(strip_alias, kAc1Strip1, kFmt24_8Float, true,
                            true)) == "tex_d24f");

  // When only k_8_8_8_8 is promoted (e.g. AC1 f:115..625), depth_into_8888
  // selects it; with depth_into_8888=false it returns null.
  const std::vector<Candidate> alias_only = {
      {"tex_8888", kAc1Base, kAc1Size, kFmt8888},
  };
  assert(std::string(select(alias_only, kAc1Base, kFmt24_8Float, true, true)) ==
         "tex_8888");
  assert(std::string(select(alias_only, kAc1Strip1, kFmt24_8Float, true,
                            true)) == "tex_8888");
  assert(select(alias_only, kAc1Base, kFmt24_8Float, true, false) == nullptr);

  // Color k_8_8_8_8 resolve at the shared base selects k_8_8_8_8 cleanly.
  assert(std::string(select(order_exact_first, kAc1Base, kFmt8888, false,
                            true)) == "tex_8888");

  // Closest preceding base still wins among two exact-format candidates.
  const std::vector<Candidate> two_exact = {
      {"outer_d24f", kAc1Base, kAc1Size, kFmt24_8Float},
      {"inner_d24f", kAc1Strip1, 0x1A4000u, kFmt24_8Float},
  };
  assert(std::string(select(two_exact, kAc1Strip1, kFmt24_8Float, true,
                            true)) == "inner_d24f");
}

void TestSourceContracts(const std::string& cpp_root) {
  const std::string vtc = ReadFileText(
      cpp_root + "/xenia/src/xenia/gpu/vulkan/vulkan_texture_cache.cc");
  const std::string vrtc = ReadFileText(
      cpp_root + "/xenia/src/xenia/gpu/vulkan/vulkan_render_target_cache.cc");

  assert(vtc.find("DECLARE_bool(vulkan_direct_host_resolve_depth_to_8888);") !=
         std::string::npos);
  assert(vtc.find("ShouldPreferComputeResolveDestCandidate(") !=
         std::string::npos);
  assert(vtc.find("MatchesResolveDestPromotionFormat(") != std::string::npos);
  // Default remains false pending HW A/B on GTA IV and AC1.
  assert(vrtc.find("vulkan_direct_host_resolve_depth_to_8888, false,") !=
         std::string::npos);
}

}  // namespace

int main(int argc, char** argv) {
  TestBug14PromotionFormatMatching();
  TestBug14ComputeLookupPrecedence();
  if (argc > 1) {
    TestSourceContracts(argv[1]);
  }
  std::printf("v051_wave_d_resolve_dest_test: PASS\n");
  return 0;
}
