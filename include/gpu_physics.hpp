#ifndef GPU_PHYSICS_HPP_
#define GPU_PHYSICS_HPP_

#include "gpu_octree.hpp"
#include "settings.hpp"

#include <raylib.h>
#include <raymath.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

class cpu_spring_system;

struct gpu_render_publish
{
    unsigned int vbo_id = 0;
    size_t count = 0;
    void* fence = nullptr; // GLsync shared with the render context
};

// OpenGL 4.3 compute backend: GPU-resident Karras LBVH + 8-bit uvec2 radix sort + fused stackless
// physics step + triple-buffered zero-copy shared render VBO.
class gpu_physics
{
private:
    struct vec4_pod
    {
        float x, y, z, w;
    };
    static_assert(sizeof(vec4_pod) == 16);

    unsigned int bbox_program = 0;
    unsigned int physics_step_program = 0;
    unsigned int constraints_program = 0;

    unsigned int morton_program = 0;
    unsigned int radix_histogram_program = 0;
    unsigned int radix_offsets_program = 0;
    unsigned int radix_scatter_program = 0;

    // 3-buffer vec4 ping-pong for Verlet integration + CSR Jacobi constraints.
    gpu_buffer positions_buffer;
    gpu_buffer previous_buffer;
    gpu_buffer next_buffer;

    // Triple-buffered vec4 export VBOs shared directly with the raylib renderer.
    std::array<gpu_buffer, 3> render_buffers{};

    gpu_buffer adj_offsets_buffer;
    gpu_buffer adj_neighbors_buffer;

    // GPU bbox + 8-bit uvec2 radix sort buffers.
    gpu_buffer bbox_partials_buffer;
    gpu_buffer bbox_bounds_buffer;
    gpu_buffer sort_elements_a_buffer;
    gpu_buffer sort_elements_b_buffer;
    gpu_buffer sort_histogram_buffer;
    gpu_buffer sort_offsets_buffer;
    gpu_buffer sort_bin_totals_buffer;

    // Pipelined 16-byte staging buffers + GPU hardware timer queries.
    std::array<gpu_buffer, 2> current_pos_staging{};
    std::array<void*, 2> inflight_fences{};
    std::array<unsigned int, 2> step_queries{};
    std::array<bool, 2> step_query_active{};
    std::array<unsigned int, 2> tree_queries{};
    std::array<bool, 2> tree_query_active{};
    int frame_slot_ = 0;
    int tree_query_slot_ = 0;

    int bbox_count = -1;
    int bbox_stage = -1;
    int bbox_block_count = -1;

    int step_count = -1;
    int step_rest_length = -1;
    int step_spring_k = -1;
    int step_dampening_k = -1;
    int step_theta2 = -1;
    int step_bh_force = -1;
    int step_softening = -1;
    int step_dt = -1;
    int step_inv_dt = -1;
    int step_inv_mass = -1;
    int step_verlet_damping = -1;
    int step_max_step = -1;
    int step_planar = -1;

    int constraints_count = -1;
    int constraints_rest_length = -1;
    int constraints_relaxation = -1;
    int constraints_planar = -1;

    int morton_count = -1;
    int morton_depth = -1;
    int radix_histogram_count = -1;
    int radix_histogram_shift = -1;
    int radix_histogram_blocks = -1;
    int radix_offsets_blocks = -1;
    int radix_offsets_stage = -1;
    int radix_scatter_count = -1;
    int radix_scatter_shift = -1;
    int radix_scatter_blocks = -1;

    std::uint64_t uploaded_topology_version = static_cast<std::uint64_t>(-1);
    bool dynamic_state_dirty = true;
    float last_dt_ = 1.0f / 90.0f;

    gpu_octree octree_;
    bool gpu_tree_ready_ = false;
    size_t gpu_tree_count_ = 0;
    float gpu_tree_build_ms_ = 0.0f;
    float last_gpu_step_ms_ = 0.0f;
    Vector3 current_pos_ = Vector3Zero();
    bool has_current_pos_ = false;

    std::vector<vec4_pod> transfer_scratch_;
    std::string error;

    auto ensure_uploaded(cpu_spring_system& mass_springs) -> bool;
    auto sort_morton_gpu(size_t count, int depth) -> unsigned int;
    auto poll_tree_timer() -> void;

public:
    gpu_physics() = default;
    ~gpu_physics();

    gpu_physics(const gpu_physics&) = delete;
    auto operator=(const gpu_physics&) -> gpu_physics& = delete;
    gpu_physics(gpu_physics&&) = delete;
    auto operator=(gpu_physics&&) -> gpu_physics& = delete;

    auto init(const std::string& shader_dir = "shader/compute") -> bool;
    auto shutdown() -> void;

    [[nodiscard]] auto memory_bytes() const -> size_t;
    [[nodiscard]] auto octree_memory_bytes() const -> size_t;

    auto build_tree(cpu_spring_system& mass_springs, const simulation_settings& cfg) -> bool;

    auto step(cpu_spring_system& mass_springs, const simulation_settings& cfg, float dt,
              bool solve_constraints, size_t current_index, bool need_cpu_readback,
              unsigned int busy_vbo_a, unsigned int busy_vbo_b, gpu_render_publish& publish_out)
        -> bool;

    [[nodiscard]] auto gpu_tree_ready() const -> bool
    {
        return gpu_tree_ready_;
    }
    [[nodiscard]] auto gpu_tree_matches(const size_t count) const -> bool
    {
        return gpu_tree_ready_ && gpu_tree_count_ == count;
    }
    [[nodiscard]] auto gpu_tree_nodes() const -> size_t
    {
        return octree_.node_count();
    }
    [[nodiscard]] auto gpu_tree_children() const -> size_t
    {
        return octree_.child_count();
    }
    [[nodiscard]] auto gpu_tree_center() const -> const Vector3&
    {
        return octree_.center();
    }
    [[nodiscard]] auto gpu_tree_stages() const -> const std::array<float, 6>&
    {
        return octree_.stage_ms();
    }
    [[nodiscard]] auto gpu_tree_build_ms() const -> float
    {
        return gpu_tree_build_ms_;
    }
    [[nodiscard]] auto last_gpu_step_ms() const -> float
    {
        return last_gpu_step_ms_;
    }
    [[nodiscard]] auto current_mass_position() const -> const Vector3&
    {
        return current_pos_;
    }
    [[nodiscard]] auto has_current_mass_position() const -> bool
    {
        return has_current_pos_;
    }

    auto mark_state_dirty() -> void;
    auto sync_to_cpu(cpu_spring_system& mass_springs) -> bool;

    static auto delete_sync(void* fence) -> void;

    [[nodiscard]] auto ok() const -> bool
    {
        return bbox_program != 0 && physics_step_program != 0 && constraints_program != 0 &&
            octree_.ok();
    }

    [[nodiscard]] auto error_message() const -> const std::string&
    {
        return error;
    }
};

#endif
