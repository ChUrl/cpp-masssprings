#ifndef OCTREE_HPP_
#define OCTREE_HPP_

#include "config.hpp"
#include "settings.hpp"
#include "util.hpp"

#include <array>
#include <utility>
#include <vector>

#include <libmorton/morton.h>
#include <raylib.h>
#include <raymath.h>

class octree
{
public:
    // Upper bound for the configurable tree depth: 10 * 3 = 30 Morton bits fits in the upper 32
    // bits of a packed u64 without truncation and keeps 32-bit signed code math overflow-free.
    static constexpr int MAX_DEPTH_LIMIT = 10;

private:
    class node
    {
    public:
        Vector3 mass_center = Vector3Zero(); // 12
        float mass_total = 0.0f;             // 4
        float size = 0.0f;    // 4 - our octree cells are cubic, so no bounds are needed
        int mass_id = -1;     // 4 - >= 0 for a leaf, -1 for an internal node
        int first_child = -1; // 4 - index into octree::children (internal nodes only)
        int child_count = 0;  // 4 - at most 8 (an int keeps the GPU std430 layout identical)

        [[nodiscard]] auto leaf() const -> bool
        {
            return mass_id >= 0;
        }
    };
    static_assert(sizeof(node) == 32, "octree::node should stay compact for cache efficiency");

    friend class gpu_physics;

    struct node_ref
    {
        u64 code;
        u32 node_idx;
    };

    std::vector<node> nodes;

    // Layout is leaves first [0, N), then internal levels appended directly bottom-up to the root.
    int root_idx = 0;

    // Build-time configuration. Force queries use these exact values so the tree and the force
    // model stay consistent even if the UI changes them later.
    int depth = 8;
    float theta = 1.6f;
    float bh_force = 3.0f;
    float softening = 0.05f;
    float mass = 1.0f;

    // Child node indices, stored contiguously per parent.
    std::vector<int> children;

    // Mass ids in Morton order of the last build.
    std::vector<u32> order;

    // Positions the tree was built from.
    std::vector<Vector3> snapshot;

    // Scratch buffers reused across builds.
    std::vector<u64> sort_scratch;
    std::vector<u64> sort_tmp;
    std::vector<std::array<u32, 256>> radix_histograms;
    std::vector<std::array<u32, 256>> radix_offsets;
    std::vector<node_ref> leaves_scratch;
    std::vector<node_ref> next_refs_scratch;

public:
    // Debug: wall time of each build stage (bbox, morton, sort, leaves, levels, flatten).
    std::array<float, 6> stage_ms{};

    octree() = default;

private:
    [[nodiscard]] INLINE static inline auto quantize_axis(float coordinate, float box_min,
                                                          float box_max, int bits) -> u32;

    [[nodiscard]] INLINE static inline auto pos_to_morton(const Vector3& p, const Vector3& root_min,
                                                          const Vector3& root_max, int bits) -> u64;

    [[nodiscard]] INLINE static inline auto path_to_ancestor(u64 leaf_code, int leaf_depth,
                                                             int target_depth) -> u64;

public:
    auto clear() -> void;
    [[nodiscard]] auto empty() const -> bool;
    [[nodiscard]] auto root() const -> const node&;
    [[nodiscard]] auto morton_order() const -> const std::vector<u32>&;
    [[nodiscard]] auto node_root_index() const -> int
    {
        return root_idx;
    }
    [[nodiscard]] auto positions_snapshot() const -> const std::vector<Vector3>&;
    [[nodiscard]] auto node_count() const -> size_t;
    [[nodiscard]] auto child_count() const -> size_t;
    [[nodiscard]] auto memory_bytes() const -> size_t;

    // Padded cubic bounds used by the Morton builder. Shared with the GPU sort so both paths
    // quantize positions identically.
    static auto compute_bounds(const std::vector<Vector3>& positions)
        -> std::pair<Vector3, Vector3>;

    static auto build_octree_morton(octree& t, const std::vector<Vector3>& positions,
                                    const std::optional<BS::thread_pool<>*>& thread_pool,
                                    const simulation_settings& settings) -> void;
    [[nodiscard]] auto calculate_force_morton(int node_idx, const Vector3& pos, int self_id) const
        -> Vector3;
};

INLINE inline auto octree::quantize_axis(const float coordinate, const float box_min,
                                         const float box_max, const int bits) -> u32
{
    const float extent = box_max - box_min;
    if (extent <= 0.0f) {
        return 0;
    }

    constexpr float almost_one = 0.99999994f; // std::nextafter(1.0f, 0.0f)
    float normalized = (coordinate - box_min) / extent;
    normalized = std::max(0.0f, std::min(normalized, almost_one));

    const u32 grid_max = (1u << bits) - 1u;
    return static_cast<u32>(normalized * static_cast<float>(grid_max));
}

INLINE inline auto octree::pos_to_morton(const Vector3& p, const Vector3& root_min,
                                         const Vector3& root_max, const int bits) -> u64
{
    const u32 x = quantize_axis(p.x, root_min.x, root_max.x, bits);
    const u32 y = quantize_axis(p.y, root_min.y, root_max.y, bits);
    const u32 z = quantize_axis(p.z, root_min.z, root_max.z, bits);
    return libmorton::morton3D_64_encode(x, y, z);
}

INLINE inline auto octree::path_to_ancestor(const u64 leaf_code, const int leaf_depth,
                                            const int target_depth) -> u64
{
    const int drop = 3 * (leaf_depth - target_depth);
    return (drop > 0) ? (leaf_code >> drop) : leaf_code;
}

#endif
