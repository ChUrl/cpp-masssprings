#ifndef MASS_SPRING_SYSTEM_HPP_
#define MASS_SPRING_SYSTEM_HPP_

#include "config.hpp"
#include "octree.hpp"

#include <cstdint>
#include <optional>
#include <raylib.h>
#include <vector>

using spring = std::pair<size_t, size_t>;

class gpu_physics;

class cpu_spring_system
{
public:
    friend class gpu_physics;

    octree tree;
    // Snapshot of the runtime settings, refreshed by the layout engine at the start of each step.
    simulation_settings cfg;

    // This is the main ownership of all the states/masses/springs.
    std::vector<Vector3> positions;
    std::vector<Vector3> previous_positions; // for verlet integration
    std::vector<Vector3> velocities;
    std::vector<Vector3> forces;

    std::vector<spring> springs;
    // Incremented whenever the graph topology changes. The GPU backend uses this to avoid
    // rebuilding its CSR upload every step.
    std::uint64_t topology_version = 0;

private:
    // Undirected CSR adjacency list shared by race-free per-node spring forces, Jacobi distance
    // constraints, and the GPU backend.
    std::vector<u32> adj_offsets;
    std::vector<u32> adj_neighbors;
    bool adjacency_dirty = true;
    u32 rng_state = 0x12345678u;

    auto rebuild_adjacency() -> void;
    auto next_unit_signed() -> float;

public:
    cpu_spring_system() = default;

    NO_COPY_NO_MOVE(cpu_spring_system);

public:
    auto clear() -> void;
    auto add_mass() -> void;
    auto add_spring(size_t a, size_t b) -> void;
    auto add_mass_springs(size_t num_masses, const std::vector<spring>& new_springs) -> void;

    [[nodiscard]] auto memory_bytes() const -> size_t;

    auto ensure_adjacency() -> void;
    auto calculate_spring_forces(threadpool thread_pool = std::nullopt) -> void;
    auto calculate_repulsion_forces(threadpool thread_pool = std::nullopt) -> void;
    // Position-based distance constraints: project compressed links back to rest_length (Jacobi).
    auto solve_distance_constraints(int iterations, threadpool thread_pool = std::nullopt) -> void;
    auto verlet_update(size_t m, float dt) -> void;
    auto update(float dt, threadpool thread_pool = std::nullopt) -> void;
};

#endif
