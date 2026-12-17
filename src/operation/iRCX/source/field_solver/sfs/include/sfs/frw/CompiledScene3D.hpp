#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "sfs/core/Config.hpp"
#include "sfs/core/Scene.hpp"
#include "sfs/frw/FRWConfig.hpp"

namespace sfs::frw {

class FRW3DSolver;
struct CompiledSceneSnapshot3D;

class CompiledScene3D {
 public:
  static constexpr std::uint32_t kVersion = 2U;

  static constexpr SceneFeatureFlags kSupportedFeatures =
      SceneFeature::kMultiLayerDiel | SceneFeature::kConductorShields;

  CompiledScene3D() = default;
  explicit CompiledScene3D(const Scene3D& scene,
                           const FRWCompileConfig& config = FRWCompileConfig{});
  explicit CompiledScene3D(Scene3D&& scene,
                           const FRWCompileConfig& config = FRWCompileConfig{});
  CompiledScene3D(const Scene3D& scene, const ParamTable& compile_table);
  CompiledScene3D(Scene3D&& scene, const ParamTable& compile_table);
  ~CompiledScene3D();

  CompiledScene3D(const CompiledScene3D&) = default;
  CompiledScene3D& operator=(const CompiledScene3D&) = default;
  CompiledScene3D(CompiledScene3D&&) noexcept = default;
  CompiledScene3D& operator=(CompiledScene3D&&) noexcept = default;

  static Status check_scene_support(const Scene3D& scene) noexcept;

  void set_scene(const Scene3D& scene, const FRWCompileConfig& config = FRWCompileConfig{});
  void set_scene(Scene3D&& scene, const FRWCompileConfig& config = FRWCompileConfig{});
  void set_scene(const Scene3D& scene, const ParamTable& compile_table);
  void set_scene(Scene3D&& scene, const ParamTable& compile_table);

  CompiledSceneSnapshot3D export_snapshot() const;
  void restore_snapshot(const CompiledSceneSnapshot3D& snapshot);

  bool empty() const noexcept { return !_impl; }
  const Scene3D& scene() const;
  const FRWCompileConfig& compile_config() const;
  std::size_t num_conductors() const;
  std::size_t num_indexed_boxes() const;
  std::size_t num_bvh_nodes() const;
  std::size_t num_octree_nodes() const;
  std::size_t num_octree_leaves() const;
  bool uses_spatial_grid() const;
  double avg_candidates_per_cell() const;
  double setup_ms() const;

 private:
  friend class FRW3DSolver;
  struct Impl;
  std::shared_ptr<const Impl> _impl;
};

struct CompiledSceneSnapshot3D {
  std::uint32_t version = CompiledScene3D::kVersion;
  bool enable_layered_diel = true;
  int unit_cube_panels = 32;
  int diel_z_slots = 16;
  double open_kill_radius_factor = 15.0;

  Scene3D scene;

  struct IndexedItemRecord {
    Box3D box{};
    int cond_id = -1;
    int orig_idx = 0;
  };

  struct BvhNodeRecord {
    Box3D bbox{};
    int right_or_first = 0;
    int count = 0;
  };

  struct OctNodeRecord {
    int first_child_or_cand = 0;
    int cand_count = 0;
  };

  std::vector<IndexedItemRecord> bvh_items;
  std::vector<BvhNodeRecord> bvh_nodes;

  bool has_octree = false;
  Box3D octree_bounds{};
  std::vector<OctNodeRecord> octree_nodes;
  std::vector<int> octree_cands;
};

}  // namespace sfs::frw
