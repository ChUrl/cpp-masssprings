#ifndef GPU_OCTREE_HPP_
#define GPU_OCTREE_HPP_

#include "settings.hpp"

#include <raylib.h>
#include <raymath.h>

#include <array>
#include <cstddef>
#include <string>

struct gpu_buffer
{
    unsigned int id = 0;
    size_t capacity = 0;
};

// GPU-resident Karras (2012) binary radix tree (LBVH) with tight AABBs and stackless escape ropes.
// Built in 4 compute dispatches directly from the Morton-sorted uvec2 buffer; root is always 0.
class gpu_octree
{
private:
    unsigned int leaves_program = 0;
    unsigned int topology_program = 0;
    unsigned int ropes_program = 0;
    unsigned int propagate_program = 0;

    gpu_buffer nodes_buffer;
    gpu_buffer order_buffer;
    gpu_buffer boxes_buffer;
    gpu_buffer parents_buffer;
    gpu_buffer visited_buffer;
    std::array<gpu_buffer, 2> center_staging{};
    std::array<void*, 2> center_fences{};
    int center_slot = 0;

    int leaves_count = -1;
    int leaves_mass = -1;
    int topology_count = -1;
    int ropes_node_count = -1;
    int propagate_count = -1;

    std::string error;

    size_t node_count_ = 0;
    size_t child_count_ = 0;
    Vector3 center_ = Vector3Zero();
    std::array<float, 6> stage_ms_{};

public:
    gpu_octree() = default;
    ~gpu_octree();

    gpu_octree(const gpu_octree&) = delete;
    auto operator=(const gpu_octree&) = delete;
    gpu_octree(gpu_octree&&) = delete;
    auto operator=(gpu_octree&&) = delete;

    auto init(const std::string& shader_dir) -> bool;
    auto shutdown() -> void;

    // Builds the LBVH (leaves, Karras topology, stackless ropes, bottom-up AABB + mass/center).
    auto build(unsigned int sorted_buffer, unsigned int positions_buffer, size_t mass_count,
               const simulation_settings& cfg) -> bool;

    auto poll_stats() -> void;

    [[nodiscard]] auto nodes() const -> unsigned int
    {
        return nodes_buffer.id;
    }
    [[nodiscard]] auto order() const -> unsigned int
    {
        return order_buffer.id;
    }
    [[nodiscard]] auto node_count() const -> size_t
    {
        return node_count_;
    }
    [[nodiscard]] auto child_count() const -> size_t
    {
        return child_count_;
    }
    [[nodiscard]] auto center() const -> const Vector3&
    {
        return center_;
    }
    [[nodiscard]] auto stage_ms() const -> const std::array<float, 6>&
    {
        return stage_ms_;
    }
    [[nodiscard]] auto memory_bytes() const -> size_t
    {
        return nodes_buffer.capacity + order_buffer.capacity + boxes_buffer.capacity +
            parents_buffer.capacity + visited_buffer.capacity + center_staging[0].capacity +
            center_staging[1].capacity;
    }
    auto set_total_ms(const float total_ms) -> void
    {
        stage_ms_ = {0.0f, 0.0f, 0.0f, 0.0f, total_ms, 0.0f};
    }
    [[nodiscard]] auto ok() const -> bool
    {
        return leaves_program != 0 && topology_program != 0 && ropes_program != 0 &&
            propagate_program != 0;
    }
    [[nodiscard]] auto error_message() const -> const std::string&
    {
        return error;
    }
};

#endif
