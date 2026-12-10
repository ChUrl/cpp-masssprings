#include "cpu_spring_system.hpp"
#include "config.hpp"

#include <algorithm>
#include <cmath>

auto cpu_spring_system::next_unit_signed() -> float
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return static_cast<float>(static_cast<i32>(rng_state)) * (1.0f / 2147483648.0f);
}

auto cpu_spring_system::memory_bytes() const -> size_t
{
    return positions.capacity() * sizeof(Vector3) +
        previous_positions.capacity() * sizeof(Vector3) + velocities.capacity() * sizeof(Vector3) +
        forces.capacity() * sizeof(Vector3) + springs.capacity() * sizeof(spring) +
        adj_offsets.capacity() * sizeof(u32) + adj_neighbors.capacity() * sizeof(u32);
}

auto cpu_spring_system::clear() -> void
{
    positions.clear();
    previous_positions.clear();
    velocities.clear();
    forces.clear();
    springs.clear();
    adj_offsets.clear();
    adj_neighbors.clear();
    adjacency_dirty = true;
    tree.clear();
    ++topology_version;
}

auto cpu_spring_system::add_mass() -> void
{
    positions.emplace_back(Vector3Zero());
    previous_positions.emplace_back(Vector3Zero());
    velocities.emplace_back(Vector3Zero());
    forces.emplace_back(Vector3Zero());
    adjacency_dirty = true;
    ++topology_version;
}

auto cpu_spring_system::add_spring(const size_t a, const size_t b) -> void
{
    // Place mass b along a small random walk from mass a so new clusters expand cleanly.
    const Vector3 mass_a = positions[a];

    Vector3 offset{next_unit_signed(), next_unit_signed(),
                   cfg.planar_graph ? 0.0f : next_unit_signed()};
    offset = Vector3Normalize(offset) * cfg.rest_length * cfg.spawn_spread;

    // If the offset moves the mass closer to the current center of mass, flip it.
    if (!tree.empty()) {
        const Vector3 mass_center_direction = Vector3Subtract(mass_a, tree.root().mass_center);
        const float mass_center_distance = Vector3Length(mass_center_direction);

        if (mass_center_distance > 0.0f &&
            Vector3DotProduct(offset, mass_center_direction) < 0.0f) {
            offset = Vector3Negate(offset);
        }
    }

    const Vector3 new_pos = mass_a + offset;
    positions[b] = new_pos;
    previous_positions[b] = new_pos;

    springs.emplace_back(a, b);
    adjacency_dirty = true;
    ++topology_version;
}

auto cpu_spring_system::add_mass_springs(const size_t num_masses,
                                         const std::vector<spring>& new_springs) -> void
{
    const size_t target_masses = positions.size() + num_masses;
    positions.reserve(target_masses);
    previous_positions.reserve(target_masses);
    velocities.reserve(target_masses);
    forces.reserve(target_masses);
    springs.reserve(springs.size() + new_springs.size());

    positions.resize(target_masses, Vector3Zero());
    previous_positions.resize(target_masses, Vector3Zero());
    velocities.resize(target_masses, Vector3Zero());
    forces.resize(target_masses, Vector3Zero());

    for (const auto& [from, to] : new_springs) {
        const Vector3 mass_a = positions[from];
        Vector3 offset{next_unit_signed(), next_unit_signed(),
                       cfg.planar_graph ? 0.0f : next_unit_signed()};
        offset = Vector3Normalize(offset) * cfg.rest_length * cfg.spawn_spread;

        if (!tree.empty()) {
            const Vector3 mass_center_direction = Vector3Subtract(mass_a, tree.root().mass_center);
            const float mass_center_distance = Vector3Length(mass_center_direction);
            if (mass_center_distance > 0.0f &&
                Vector3DotProduct(offset, mass_center_direction) < 0.0f) {
                offset = Vector3Negate(offset);
            }
        }

        const Vector3 new_pos = mass_a + offset;
        positions[to] = new_pos;
        previous_positions[to] = new_pos;
        springs.emplace_back(from, to);
    }

    adjacency_dirty = true;
    ++topology_version;
}

auto cpu_spring_system::rebuild_adjacency() -> void
{
    const size_t count = positions.size();
    adj_offsets.assign(count + 1, 0);
    for (const auto& [a, b] : springs) {
        ++adj_offsets[a + 1];
        ++adj_offsets[b + 1];
    }
    for (size_t i = 1; i < adj_offsets.size(); ++i) {
        adj_offsets[i] += adj_offsets[i - 1];
    }

    adj_neighbors.resize(springs.size() * 2);
    std::vector<u32> cursor = adj_offsets;
    for (const auto& [a, b] : springs) {
        adj_neighbors[cursor[a]++] = static_cast<u32>(b);
        adj_neighbors[cursor[b]++] = static_cast<u32>(a);
    }

    adjacency_dirty = false;
}

auto cpu_spring_system::ensure_adjacency() -> void
{
    if (adjacency_dirty) {
        rebuild_adjacency();
    }
}

auto cpu_spring_system::calculate_spring_forces(const threadpool thread_pool) -> void
{
#ifdef TRACY
    ZoneScoped;
#endif

    ensure_adjacency();

    // One task per mass summing its incident CSR edges: race-free, deterministic, and overwrites
    // forces[m] directly so no separate clear pass is required.
    const auto solve_node = [&](const int m)
    {
        const size_t idx = static_cast<size_t>(m);
        const Vector3 a_pos = positions[idx];
        const Vector3 a_vel = velocities[idx];

        Vector3 total = Vector3Zero();
        const u32 begin = adj_offsets[idx];
        const u32 end = adj_offsets[idx + 1];
        for (u32 entry = begin; entry < end; ++entry) {
            const u32 other = adj_neighbors[entry];
            const Vector3 delta_pos = a_pos - positions[other];
            const Vector3 delta_vel = a_vel - velocities[other];

            const float sq_len = Vector3DotProduct(delta_pos, delta_pos);
            if (sq_len < 1e-12f) {
                continue;
            }

            const float inv_len = 1.0f / std::sqrt(sq_len);
            const float len = sq_len * inv_len;
            if (len <= cfg.rest_length) {
                continue;
            }

            const float hooke = cfg.spring_k * (len - cfg.rest_length);
            const float dampening =
                cfg.dampening_k * Vector3DotProduct(delta_vel, delta_pos) * inv_len;
            total += Vector3Scale(delta_pos, -(hooke + dampening) * inv_len);
        }

        forces[idx] = total;
    };

    const size_t count = positions.size();
    if (thread_pool) {
        (*thread_pool)
            ->submit_loop(0, static_cast<int>(count), solve_node, cfg.small_task_block_size)
            .wait();
    } else {
        for (size_t i = 0; i < count; ++i) {
            solve_node(static_cast<int>(i));
        }
    }
}

auto cpu_spring_system::calculate_repulsion_forces(const threadpool thread_pool) -> void
{
#ifdef TRACY
    ZoneScoped;
#endif

    const std::vector<u32>& order = tree.morton_order();
    const bool use_morton_order = order.size() == positions.size();
    const size_t count = positions.size();

    const std::vector<Vector3>& query_positions = tree.positions_snapshot();
    const bool use_snapshot = query_positions.size() == positions.size();

    const auto solve_octree = [&](const int i)
    {
        const u32 mass = use_morton_order ? order[i] : static_cast<u32>(i);
        const Vector3& query = use_snapshot ? query_positions[mass] : positions[mass];
        const Vector3 force =
            tree.calculate_force_morton(tree.node_root_index(), query, static_cast<int>(mass));

        forces[mass] += force;
    };

    if (thread_pool) {
        (*thread_pool)
            ->submit_loop(0, static_cast<int>(count), solve_octree, cfg.large_task_block_size)
            .wait();
    } else {
        for (size_t i = 0; i < count; ++i) {
            solve_octree(static_cast<int>(i));
        }
    }
}

auto cpu_spring_system::verlet_update(const size_t m, const float dt) -> void
{
    const Vector3 acc = (forces[m] / cfg.mass) * dt * dt;
    const Vector3 pos = positions[m];

    // Velocity at the start of this step (used by spring damping on the next step).
    velocities[m] = (pos - previous_positions[m]) / dt;

    Vector3 delta_pos = pos - previous_positions[m];
    delta_pos *= 1.0f - cfg.verlet_dampening;

    Vector3 step = delta_pos + acc;

    const float step_sq = Vector3LengthSqr(step);
    if (step_sq > cfg.max_step * cfg.max_step) {
        step *= cfg.max_step / std::sqrt(step_sq);
    }

    positions[m] += step;
    previous_positions[m] = pos;

    if (cfg.planar_graph) {
        positions[m].z = 0.0f;
        previous_positions[m].z = 0.0f;
        velocities[m].z = 0.0f;
    }
}

auto cpu_spring_system::solve_distance_constraints(const int iterations,
                                                   const threadpool thread_pool) -> void
{
#ifdef TRACY
    ZoneScoped;
#endif

    if (springs.empty()) {
        return;
    }

    ensure_adjacency();
    const size_t count = positions.size();
    // Reuse `forces` as the Jacobi output buffer (dead after verlet_update).
    forces.resize(count);

    for (int iteration = 0; iteration < iterations; ++iteration) {
        const auto solve_node = [&](const int m)
        {
            const size_t idx = static_cast<size_t>(m);
            const Vector3 pos = positions[idx];
            const u32 begin = adj_offsets[idx];
            const u32 end = adj_offsets[idx + 1];

            Vector3 correction = Vector3Zero();
            u32 hits = 0;
            for (u32 entry = begin; entry < end; ++entry) {
                const Vector3 delta = pos - positions[adj_neighbors[entry]];
                const float len_sq = Vector3DotProduct(delta, delta);
                if (len_sq < 1e-12f) {
                    continue;
                }

                const float inv_len = 1.0f / std::sqrt(len_sq);
                const float len = len_sq * inv_len;
                if (len >= cfg.rest_length) {
                    continue;
                }

                correction -= delta * ((1.0f - cfg.rest_length * inv_len) * 0.5f);
                ++hits;
            }

            Vector3 new_pos = pos;
            if (hits > 0) {
                new_pos += correction * (cfg.constraint_relaxation / static_cast<float>(hits));
            }
            if (cfg.planar_graph) {
                new_pos.z = 0.0f;
            }
            forces[idx] = new_pos;
        };

        if (thread_pool) {
            (*thread_pool)
                ->submit_loop(0, static_cast<int>(count), solve_node, cfg.small_task_block_size)
                .wait();
        } else {
            for (size_t i = 0; i < count; ++i) {
                solve_node(static_cast<int>(i));
            }
        }

        positions.swap(forces);
    }
}

auto cpu_spring_system::update(const float dt, const threadpool thread_pool) -> void
{
#ifdef TRACY
    ZoneScoped;
#endif

    const auto step_one = [&](const int i) { verlet_update(static_cast<size_t>(i), dt); };

    if (thread_pool) {
        (*thread_pool)
            ->submit_loop(0, static_cast<int>(positions.size()), step_one, cfg.small_task_block_size)
            .wait();
    } else {
        for (size_t i = 0; i < positions.size(); ++i) {
            step_one(static_cast<int>(i));
        }
    }
}
