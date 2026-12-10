#include "octree.hpp"
#include "config.hpp"

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <raymath.h>

auto octree::clear() -> void
{
    nodes.clear();
    children.clear();
    order.clear();
    snapshot.clear();
    root_idx = 0;
}

auto octree::morton_order() const -> const std::vector<u32>&
{
    return order;
}

auto octree::positions_snapshot() const -> const std::vector<Vector3>&
{
    return snapshot;
}

auto octree::node_count() const -> size_t
{
    return nodes.size();
}

auto octree::memory_bytes() const -> size_t
{
    return nodes.capacity() * sizeof(node) + children.capacity() * sizeof(int) +
        order.capacity() * sizeof(u32) + snapshot.capacity() * sizeof(Vector3) +
        sort_scratch.capacity() * sizeof(u64) + sort_tmp.capacity() * sizeof(u64) +
        radix_histograms.capacity() * sizeof(std::array<u32, 256>) +
        radix_offsets.capacity() * sizeof(std::array<u32, 256>) +
        leaves_scratch.capacity() * sizeof(node_ref) +
        next_refs_scratch.capacity() * sizeof(node_ref);
}

auto octree::child_count() const -> size_t
{
    return children.size();
}

auto octree::empty() const -> bool
{
    return nodes.empty();
}

auto octree::root() const -> const node&
{
    return nodes[static_cast<size_t>(root_idx)];
}

auto octree::compute_bounds(const std::vector<Vector3>& positions) -> std::pair<Vector3, Vector3>
{
    if (positions.empty()) {
        return {Vector3Zero(), Vector3Zero()};
    }

    Vector3 root_min{FLT_MAX, FLT_MAX, FLT_MAX};
    Vector3 root_max{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    for (const auto& [x, y, z] : positions) {
        root_min.x = std::min(root_min.x, x);
        root_max.x = std::max(root_max.x, x);
        root_min.y = std::min(root_min.y, y);
        root_max.y = std::max(root_max.y, y);
        root_min.z = std::min(root_min.z, z);
        root_max.z = std::max(root_max.z, z);
    }

    constexpr float pad = 1.0f;
    root_min = Vector3Subtract(root_min, Vector3Scale(Vector3One(), pad));
    root_max = Vector3Add(root_max, Vector3Scale(Vector3One(), pad));

    const float max_extent =
        std::max({root_max.x - root_min.x, root_max.y - root_min.y, root_max.z - root_min.z});
    root_max = Vector3Add(root_min, Vector3Scale(Vector3One(), max_extent));
    return {root_min, root_max};
}

auto octree::build_octree_morton(octree& t, const std::vector<Vector3>& positions,
                                 const std::optional<BS::thread_pool<>*>& thread_pool,
                                 const simulation_settings& settings) -> void
{
#ifdef TRACY
    ZoneScoped;
#endif

    t.clear();
    if (positions.empty()) {
        return;
    }

    t.depth = std::clamp(settings.max_depth, 6, MAX_DEPTH_LIMIT);
    t.theta = settings.theta;
    t.bh_force = settings.bh_force;
    t.softening = settings.softening;
    t.mass = settings.mass;
    const int depth = t.depth;
    const bool parallel = thread_pool.has_value();

    // Keep the exact configuration the tree is built from; force queries use this snapshot.
    t.snapshot = positions;

    auto stage_start = std::chrono::high_resolution_clock::now();
    const auto mark_stage = [&](const int idx)
    {
        const auto now = std::chrono::high_resolution_clock::now();
        t.stage_ms[idx] = std::chrono::duration<float, std::milli>(now - stage_start).count();
        stage_start = now;
    };

    const auto [root_min, root_max] = compute_bounds(positions);
    const float root_extent = root_max.x - root_min.x; // cubic
    mark_stage(0);

    auto& sort_container = t.sort_scratch;
    sort_container.resize(positions.size());

    const auto calculate_morton = [&](const u32 i)
    { sort_container[i] = (pos_to_morton(positions[i], root_min, root_max, depth) << 32) | i; };

    if (parallel) {
        (*thread_pool)
            ->submit_loop(0, positions.size(), calculate_morton, settings.small_task_block_size)
            .wait();
    } else {
        for (u32 i = 0; i < positions.size(); ++i) {
            calculate_morton(i);
        }
    }
    mark_stage(1);

    // 8-bit LSD radix sort (256 buckets = 1 KiB per thread, L1-resident) over the 3*depth code
    // bits stored in the upper 32 bits of each u64. Scratch buffers are reused across builds.
    {
        auto& sort_tmp = t.sort_tmp;
        sort_tmp.resize(sort_container.size());

        auto* src = &sort_container;
        auto* dst = &sort_tmp;
        const size_t count = sort_container.size();

        if (parallel && count >= 4096) {
            const int chunk_count =
                std::min(16, static_cast<int>((*thread_pool)->get_thread_count()));
            const auto chunk_begin = [&](const int chunk)
            { return count * static_cast<size_t>(chunk) / static_cast<size_t>(chunk_count); };
            const auto chunk_end = [&](const int chunk)
            { return count * static_cast<size_t>(chunk + 1) / static_cast<size_t>(chunk_count); };

            auto& histograms = t.radix_histograms;
            auto& chunk_offsets = t.radix_offsets;
            histograms.resize(static_cast<size_t>(chunk_count));
            chunk_offsets.resize(static_cast<size_t>(chunk_count));

            for (int shift = 32; shift < 32 + 3 * depth; shift += 8) {
                const auto build_histogram = [&](const int chunk)
                {
                    auto& histogram = histograms[static_cast<size_t>(chunk)];
                    histogram.fill(0);
                    const size_t begin = chunk_begin(chunk);
                    const size_t end = chunk_end(chunk);
                    for (size_t i = begin; i < end; ++i) {
                        ++histogram[((*src)[i] >> shift) & 0xFFu];
                    }
                };
                (*thread_pool)->submit_loop(0, chunk_count, build_histogram).wait();

                std::array<u32, 256> running{};
                u32 sum = 0;
                for (size_t bucket = 0; bucket < 256; ++bucket) {
                    running[bucket] = sum;
                    for (int chunk = 0; chunk < chunk_count; ++chunk) {
                        sum += histograms[static_cast<size_t>(chunk)][bucket];
                    }
                }

                for (int chunk = 0; chunk < chunk_count; ++chunk) {
                    auto& offsets = chunk_offsets[static_cast<size_t>(chunk)];
                    offsets = running;
                    const auto& hist = histograms[static_cast<size_t>(chunk)];
                    for (size_t bucket = 0; bucket < 256; ++bucket) {
                        running[bucket] += hist[bucket];
                    }
                }

                const auto scatter = [&](const int chunk)
                {
                    auto& offsets = chunk_offsets[static_cast<size_t>(chunk)];
                    const size_t begin = chunk_begin(chunk);
                    const size_t end = chunk_end(chunk);
                    for (size_t i = begin; i < end; ++i) {
                        const u64 key = (*src)[i];
                        (*dst)[offsets[(key >> shift) & 0xFFu]++] = key;
                    }
                };
                (*thread_pool)->submit_loop(0, chunk_count, scatter).wait();

                std::swap(src, dst);
            }
        } else {
            for (int shift = 32; shift < 32 + 3 * depth; shift += 8) {
                std::array<u32, 256> histogram{};
                for (const u64 key : *src) {
                    ++histogram[(key >> shift) & 0xFFu];
                }

                u32 sum = 0;
                for (u32& bucket : histogram) {
                    const u32 c = bucket;
                    bucket = sum;
                    sum += c;
                }

                for (const u64 key : *src) {
                    (*dst)[histogram[(key >> shift) & 0xFFu]++] = key;
                }

                std::swap(src, dst);
            }
        }

        if (src != &sort_container) {
            sort_container.swap(sort_tmp);
        }
    }

    // Resolve duplicate leaf cells by bumping the code monotonically so every internal node has
    // at most 8 children without perturbing actual positions.
    for (size_t i = 1; i < sort_container.size(); ++i) {
        const u64 previous_code = sort_container[i - 1] >> 32;
        if ((sort_container[i] >> 32) <= previous_code) {
            sort_container[i] = ((previous_code + 1) << 32) | static_cast<u32>(sort_container[i]);
        }
    }
    mark_stage(2);

    const size_t leaf_count = sort_container.size();
    t.order.resize(leaf_count);

    auto& leaves = t.leaves_scratch;
    leaves.resize(leaf_count);

    // Leaves live directly at [0, leaf_count); internal nodes are appended directly after them,
    // eliminating the intermediate per-level buffers and the flatten/index-rewrite stage.
    t.nodes.clear();
    t.nodes.reserve(leaf_count * 2);
    t.nodes.resize(leaf_count);
    t.children.reserve(leaf_count * 2);

    const float leaf_size = root_extent / static_cast<float>(1u << depth);
    const auto write_leaf = [&](const int i)
    {
        const size_t idx = static_cast<size_t>(i);
        const u64 key = sort_container[idx];
        const u32 id = static_cast<u32>(key);

        node& leaf = t.nodes[idx];
        leaf.mass_id = static_cast<int>(id);
        leaf.size = leaf_size;
        leaf.mass_total = t.mass;
        leaf.mass_center = positions[id];
        leaf.first_child = -1;
        leaf.child_count = 0;

        t.order[idx] = id;
        leaves[idx] = {key >> 32, static_cast<u32>(idx)};
    };

    if (parallel && leaf_count >= 4096) {
        (*thread_pool)
            ->submit_loop(0, static_cast<int>(leaf_count), write_leaf,
                          settings.small_task_block_size)
            .wait();
    } else {
        for (size_t i = 0; i < leaf_count; ++i) {
            write_leaf(static_cast<int>(i));
        }
    }
    mark_stage(3);

    auto& next_refs = t.next_refs_scratch;

    // Build internal levels bottom-up, appending directly into t.nodes with final global indices.
    for (int current_depth = depth - 1; current_depth >= 0; --current_depth) {
        next_refs.clear();
        next_refs.reserve(leaves.size());

        if (leaves.size() <= 1) {
            break;
        }

        const float parent_size = root_extent / static_cast<float>(1u << current_depth);

        size_t group_begin = 0;
        u64 key = path_to_ancestor(leaves[0].code, depth, current_depth);
        for (size_t i = 1; i <= leaves.size(); ++i) {
            const u64 next_key = (i < leaves.size())
                ? path_to_ancestor(leaves[i].code, depth, current_depth)
                : ~0ull;
            if (next_key == key) {
                continue;
            }

            const size_t group_size = i - group_begin;
            if (group_size == 1) {
                // Unary compression: carry the existing node reference upward unchanged.
                next_refs.push_back(leaves[group_begin]);
            } else {
                Vector3 center = Vector3Zero();
                float mass_total = 0.0f;
                const int first_child = static_cast<int>(t.children.size());

                for (size_t k = group_begin; k < i; ++k) {
                    const u32 child_idx = leaves[k].node_idx;
                    const node& child = t.nodes[child_idx];
                    center.x += child.mass_center.x * child.mass_total;
                    center.y += child.mass_center.y * child.mass_total;
                    center.z += child.mass_center.z * child.mass_total;
                    mass_total += child.mass_total;
                    t.children.push_back(static_cast<int>(child_idx));
                }

                node parent;
                parent.mass_id = -1;
                parent.size = parent_size;
                parent.first_child = first_child;
                parent.child_count = static_cast<int>(group_size);
                parent.mass_total = mass_total;
                parent.mass_center = Vector3Scale(center, 1.0f / mass_total);

                const u32 parent_idx = static_cast<u32>(t.nodes.size());
                t.nodes.push_back(parent);
                next_refs.push_back({leaves[group_begin].code, parent_idx});
            }

            group_begin = i;
            key = next_key;
        }

        leaves.swap(next_refs);
    }

    t.root_idx = leaves.empty() ? 0 : static_cast<int>(leaves[0].node_idx);
    mark_stage(4);
    t.stage_ms[5] = 0.0f;
}

auto octree::calculate_force_morton(const int node_idx, const Vector3& pos, const int self_id) const
    -> Vector3
{
    if (node_idx < 0) {
        return Vector3Zero();
    }

    float fx = 0.0f;
    float fy = 0.0f;
    float fz = 0.0f;

    std::array<int, 1 + 7 * MAX_DEPTH_LIMIT> stack{};
    size_t stack_size = 0;
    stack[stack_size++] = node_idx;

    const float theta2 = theta * theta;

    while (stack_size > 0) {
        const int idx = stack[--stack_size];

        const node& n = nodes[idx];
        const bool is_leaf = n.leaf();

        if (is_leaf && n.mass_id == self_id) {
            continue;
        }

        const float dx = pos.x - n.mass_center.x;
        const float dy = pos.y - n.mass_center.y;
        const float dz = pos.z - n.mass_center.z;

        const float dist_sq = dx * dx + dy * dy + dz * dz + softening;

        // Barnes-Hut criterion (division-free).
        if (is_leaf || (n.size * n.size) < theta2 * dist_sq) {
            const float inv_dist = 1.0f / std::sqrt(dist_sq);
            const float s = bh_force * n.mass_total * (inv_dist * inv_dist * inv_dist);
            fx += dx * s;
            fy += dy * s;
            fz += dz * s;
            continue;
        }

        const int first_child = n.first_child;
        const int end = first_child + n.child_count;
        for (int c = first_child; c < end; ++c) {
            stack[stack_size++] = children[c];
        }
    }

    return Vector3{fx, fy, fz};
}
