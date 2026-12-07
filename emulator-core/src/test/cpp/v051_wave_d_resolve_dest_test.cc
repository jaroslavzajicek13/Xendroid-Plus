// Pure C++20 unit & source-contract tests for v0.5.1 Wave D resolve-dest fixes:
// - BUG-14: Depth (k_24_8 / k_24_8_FLOAT) -> k_8_8_8_8 resolve-dest promotion
//           gating and deterministic exact-format precedence in
//           GetResolveDestStorageViewForCompute (AC1 1D990000 / GTA IV 049E8000).
// - BUG-15: 64bpp promotion gating + XE_RESOLVE_HOST_TEXTURE_64BPP shaders,
//           vertical column coverage (RoF 560x720 + 528x720, AC1 4x1024x1024),
//           invalidation parity, and 2D array slice matching (RoF 1024x1024x2).

#include "xenia/gpu/vulkan/in_pass_resolve_logic.h"

#include <array>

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

void TestBug15SixtyFourBppGating() {
  // Plain 64bpp formats (R32G32_SFLOAT, R16G16B16A16_SFLOAT/UNORM/SNORM).
  assert(ShouldPromote64bppResolveDest(true, false, false, true, false));
  assert(ShouldPromote64bppResolveDest(true, false, false, false, true));
  assert(ShouldPromote64bppResolveDest(true, false, false, true, true));
  // Never promote asymmetrically when neither compute 64bpp nor in-pass can store.
  assert(!ShouldPromote64bppResolveDest(true, false, false, false, false));

  // R16G16B16A16_UNORM with kLoadShaderIndex64bpb (RoF k_16_16_16_16).
  assert(ShouldPromote64bppResolveDest(true, false, true, true, false));
  assert(ShouldPromote64bppResolveDest(true, false, true, false, true));
  assert(!ShouldPromote64bppResolveDest(true, false, true, false, false));

  // R16G16B16A16_UNORM with R11G11B10 expansion (direct compute only).
  assert(ShouldPromote64bppResolveDest(false, true, true, true, false));
  assert(!ShouldPromote64bppResolveDest(false, true, true, false, true));
  assert(!ShouldPromote64bppResolveDest(false, true, false, true, true));

  // Non-64bpb converting load shaders (e.g. EXPAND / float fallback) rejected.
  assert(!ShouldPromote64bppResolveDest(false, false, false, true, true));
  assert(!ShouldPromote64bppResolveDest(false, false, true, true, true));
}

void TestBug15VerticalColumnsAndInvalidationParity() {
  // RoF 1088x720 resolved as two vertical columns: 560x720 + 528x720.
  StoreRectCoverage cov{};
  assert(!cov.Any());
  assert(!cov.RecordRect(0, 0, 560, 720, 1088, 720));
  assert(cov.Any());
  assert(cov.cols.CoveredPrefix() == 560u);
  assert(cov.rows.CoveredPrefix() == 0u);
  assert(cov.RecordRect(560, 0, 528, 720, 1088, 720));
  assert(cov.IsFullyCovered(1088, 720));
  assert(cov.cols.CoveredPrefix() == 1088u);

  // Clear() resets BOTH rows and cols in strict parity.
  cov.RecordRect(0, 0, 1088, 360, 1088, 720);
  assert(cov.rows.CoveredPrefix() == 360u);
  cov.Clear();
  assert(!cov.Any());
  assert(cov.rows.CoveredPrefix() == 0u);
  assert(cov.cols.CoveredPrefix() == 0u);
  assert(!cov.IsFullyCovered(1088, 720));

  // Gap between vertical columns must NOT claim full coverage.
  assert(!cov.RecordRect(0, 0, 500, 720, 1088, 720));
  assert(!cov.RecordRect(560, 0, 528, 720, 1088, 720));
  assert(!cov.IsFullyCovered(1088, 720));
  // Filling the gap [500, 560) completes coverage.
  assert(cov.RecordRect(500, 0, 60, 720, 1088, 720));

  // Partial-height column must NOT count toward column coverage.
  cov.Clear();
  assert(!cov.RecordRect(0, 0, 560, 700, 1088, 720));
  assert(!cov.RecordRect(560, 0, 528, 720, 1088, 720));
  assert(!cov.IsFullyCovered(1088, 720));

  // AC1 4096x1024 shadow atlas resolved out-of-order: 0, 1024, 3072, 2048.
  cov.Clear();
  assert(!cov.RecordRect(0, 0, 1024, 1024, 4096, 1024));
  assert(!cov.RecordRect(1024, 0, 1024, 1024, 4096, 1024));
  assert(!cov.RecordRect(3072, 0, 1024, 1024, 4096, 1024));
  assert(!cov.IsFullyCovered(4096, 1024));
  assert(cov.RecordRect(2048, 0, 1024, 1024, 4096, 1024));
  assert(cov.IsFullyCovered(4096, 1024));

  // Overhanging negative origin clips cleanly.
  cov.Clear();
  assert(!cov.RecordRect(-16, -8, 576, 736, 1088, 720));
  assert(cov.cols.CoveredPrefix() == 560u);
  assert(cov.RecordRect(560, 0, 600, 720, 1088, 720));

  // EvaluateResolveDestsCoverSurface with vertical columns + chronological cut.
  constexpr size_t kHist = 8;
  std::array<ResolveDestCoverageEntry, kHist> ring{};
  auto make_col = [](uint32_t base, uint32_t x0, uint32_t w, uint32_t wrote) {
    ResolveDestCoverageEntry e{};
    e.base = base;
    e.pitch_div_32 = 34u;
    e.x0 = x0;
    e.y0 = 0u;
    e.width = w;
    e.height = 720u;
    e.base_format = kFmt8888;
    e.endian = 1u;
    e.is_array = 0u;
    e.wrote_texture = wrote;
    e.frame = 42u;
    return e;
  };
  constexpr uint32_t kBase = 0x030B9000u;
  constexpr uint32_t kSize = 0x600000u;
  ring[0] = make_col(kBase, 0u, 560u, 1u);
  ring[1] = make_col(kBase + 0x20000u, 560u, 528u, 1u);
  assert(EvaluateResolveDestsCoverSurface<kHist>(
      2u, kBase, kSize, 34u, 1088u, 720u, kFmt8888, 1u, 42u,
      [&](size_t i) { return ring[i]; }));

  // Non-storing same-base overwrite of [0, 560) invalidates column coverage.
  ring[2] = make_col(kBase, 0u, 560u, 0u);
  assert(!EvaluateResolveDestsCoverSurface<kHist>(
      3u, kBase, kSize, 34u, 1088u, 720u, kFmt8888, 1u, 42u,
      [&](size_t i) { return ring[i]; }));

  // Re-storing [0, 560) restores full coverage.
  ring[3] = make_col(kBase, 0u, 560u, 1u);
  assert(EvaluateResolveDestsCoverSurface<kHist>(
      4u, kBase, kSize, 34u, 1088u, 720u, kFmt8888, 1u, 42u,
      [&](size_t i) { return ring[i]; }));

  // Shifted-base column with x0 == 0 could target another texture -> clears!
  ring[4] = make_col(kBase + 0x20000u, 0u, 528u, 1u);
  assert(!EvaluateResolveDestsCoverSurface<kHist>(
      5u, kBase, kSize, 34u, 1088u, 720u, kFmt8888, 1u, 42u,
      [&](size_t i) { return ring[i]; }));
}

void TestBug15TwoDArraySliceMatching() {
  // Plain 2D (1 layer): allowed for k2DOrStacked, not array-tiled.
  assert(CanPromoteResolveDestDimension(true, 1u, false, 0u, 720u, 720u));
  assert(!CanPromoteResolveDestDimension(false, 1u, false, 0u, 720u, 720u));
  assert(!CanPromoteResolveDestDimension(true, 1u, true, 0u, 720u, 720u));

  // RoF 1024x1024 x 2 shadow map: plain 2D per-slice resolve allowed.
  assert(CanPromoteResolveDestDimension(true, 2u, false, 0u, 1024u, 1024u));
  // 3D / cube (is_2d_or_stacked == false) rejected.
  assert(!CanPromoteResolveDestDimension(false, 2u, false, 0u, 1024u, 1024u));
  assert(!CanPromoteResolveDestDimension(false, 6u, false, 0u, 512u, 512u));
  // copy_dest_array == 1 (3D-tiled Z slices) rejected.
  assert(!CanPromoteResolveDestDimension(true, 2u, true, 0u, 1024u, 1024u));
  // GoW3 16x16 x 16 color grading volume resolved as one 16x512 strip rejected.
  assert(!CanPromoteResolveDestDimension(true, 16u, false, 0u, 512u, 16u));
  // Above kMaxPromotedResolveDestArrayLayers rejected.
  assert(!CanPromoteResolveDestDimension(
      true, kMaxPromotedResolveDestArrayLayers + 1u, false, 0u, 64u, 64u));

  // Exact slice offset matching: RoF 0x05652000 (+0) and 0x05A52000 (+0x400000).
  constexpr uint32_t kSliceBytes = 0x400000u;
  uint32_t slice = 99u;
  assert(MatchResolveDest2DArraySlice(0u, kSliceBytes, 2u, slice) &&
         slice == 0u);
  assert(MatchResolveDest2DArraySlice(kSliceBytes, kSliceBytes, 2u, slice) &&
         slice == 1u);
  // Out-of-bounds slice index rejected.
  assert(!MatchResolveDest2DArraySlice(2u * kSliceBytes, kSliceBytes, 2u,
                                       slice));
  // Misaligned intra-slice offset rejected.
  assert(!MatchResolveDest2DArraySlice(0x200000u, kSliceBytes, 2u, slice));
  assert(!MatchResolveDest2DArraySlice(kSliceBytes + 4096u, kSliceBytes, 2u,
                                       slice));
  // Degenerate zero stride or single layer rejected.
  assert(!MatchResolveDest2DArraySlice(0u, 0u, 2u, slice));
  assert(!MatchResolveDest2DArraySlice(0u, kSliceBytes, 1u, slice));
}

void TestSourceContracts(const std::string& cpp_root) {
  const std::string vtc = ReadFileText(
      cpp_root + "/xenia/src/xenia/gpu/vulkan/vulkan_texture_cache.cc");
  const std::string vtc_h = ReadFileText(
      cpp_root + "/xenia/src/xenia/gpu/vulkan/vulkan_texture_cache.h");
  const std::string vrtc = ReadFileText(
      cpp_root + "/xenia/src/xenia/gpu/vulkan/vulkan_render_target_cache.cc");
  const std::string tex_xesli = ReadFileText(
      cpp_root + "/xenia/src/xenia/gpu/shaders/resolve_host_texture.xesli");
  const std::string col_xesli = ReadFileText(
      cpp_root + "/xenia/src/xenia/gpu/shaders/resolve_host_color.xesli");

  assert(vtc.find("DECLARE_bool(vulkan_direct_host_resolve_depth_to_8888);") !=
         std::string::npos);
  assert(vtc.find("ShouldPreferComputeResolveDestCandidate(") !=
         std::string::npos);
  assert(vtc.find("MatchesResolveDestPromotionFormat(") != std::string::npos);
  // Default remains false pending HW A/B on GTA IV and AC1.
  assert(vrtc.find("vulkan_direct_host_resolve_depth_to_8888, false,") !=
         std::string::npos);

  // BUG-15 contracts: 64bpp shaders + vrtc + vtc + leak-free slice view teardown.
  assert(tex_xesli.find("XE_RESOLVE_HOST_TEXTURE_64BPP") != std::string::npos);
  assert(tex_xesli.find("XeResolveHostTextureStore4_64bpp") !=
         std::string::npos);
  assert(col_xesli.find("XeResolveHostTextureStore4_64bpp") !=
         std::string::npos);
  assert(vrtc.find("kFastColor64bpp") != std::string::npos);
  assert(vrtc.find("kFullColor64bpp") != std::string::npos);
  assert(vtc.find("ShouldPromote64bppResolveDest(") != std::string::npos);
  assert(vtc.find("VK_FORMAT_R16G16B16A16_SNORM") != std::string::npos);
  assert(vtc.find("CanPromoteResolveDestDimension(") != std::string::npos);
  assert(vtc.find("MatchResolveDest2DArraySlice(") != std::string::npos);
  assert(vtc.find("for (VkImageView slice_view : resolve_dest_slice_views_)") !=
         std::string::npos);
  assert(vtc_h.find("resolve_dest_slice_views_") != std::string::npos);
  assert(vtc_h.find("store_covered_cols()") != std::string::npos);
}

}  // namespace

int main(int argc, char** argv) {
  TestBug14PromotionFormatMatching();
  TestBug14ComputeLookupPrecedence();
  TestBug15SixtyFourBppGating();
  TestBug15VerticalColumnsAndInvalidationParity();
  TestBug15TwoDArraySliceMatching();
  if (argc > 1) {
    TestSourceContracts(argv[1]);
  }
  std::printf("v051_wave_d_resolve_dest_test: PASS\n");
  return 0;
}
