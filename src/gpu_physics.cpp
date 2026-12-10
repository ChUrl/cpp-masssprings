#include "gpu_physics.hpp"
#include "cpu_spring_system.hpp"
#include "gl_compute.hpp"
#include "octree.hpp"

#include <algorithm>
#include <utility>

namespace
{
constexpr unsigned int sort_block_size = 256;
constexpr unsigned int bbox_max_groups = 256;
constexpr size_t sort_element_bytes = 2 * sizeof(std::uint32_t); // uvec2(code, mass_id)
} // namespace

gpu_physics::~gpu_physics()
{
    shutdown();
}

auto gpu_physics::delete_sync(void* fence) -> void
{
    if (fence != nullptr) {
        glDeleteSync(static_cast<GLsync>(fence));
    }
}

auto gpu_physics::init(const std::string& shader_dir) -> bool
{
    shutdown();

    if (!gl_compute::compile_program(shader_dir + "/bbox_reduce.comp", bbox_program, error) ||
        !gl_compute::compile_program(shader_dir + "/physics_step.comp", physics_step_program,
                                     error) ||
        !gl_compute::compile_program(shader_dir + "/constraints.comp", constraints_program,
                                     error) ||
        !gl_compute::compile_program(shader_dir + "/morton.comp", morton_program, error) ||
        !gl_compute::compile_program(shader_dir + "/radix_histogram.comp", radix_histogram_program,
                                     error) ||
        !gl_compute::compile_program(shader_dir + "/radix_offsets.comp", radix_offsets_program,
                                     error) ||
        !gl_compute::compile_program(shader_dir + "/radix_scatter.comp", radix_scatter_program,
                                     error)) {
        shutdown();
        return false;
    }

    bbox_count = glGetUniformLocation(bbox_program, "count");
    bbox_stage = glGetUniformLocation(bbox_program, "stage");
    bbox_block_count = glGetUniformLocation(bbox_program, "blockCount");

    step_count = glGetUniformLocation(physics_step_program, "count");
    step_rest_length = glGetUniformLocation(physics_step_program, "restLength");
    step_spring_k = glGetUniformLocation(physics_step_program, "springK");
    step_dampening_k = glGetUniformLocation(physics_step_program, "dampeningK");
    step_theta2 = glGetUniformLocation(physics_step_program, "theta2");
    step_bh_force = glGetUniformLocation(physics_step_program, "bhForce");
    step_softening = glGetUniformLocation(physics_step_program, "softening");
    step_dt = glGetUniformLocation(physics_step_program, "dt");
    step_inv_dt = glGetUniformLocation(physics_step_program, "invDt");
    step_inv_mass = glGetUniformLocation(physics_step_program, "invMass");
    step_verlet_damping = glGetUniformLocation(physics_step_program, "verletDamping");
    step_max_step = glGetUniformLocation(physics_step_program, "maxStep");
    step_planar = glGetUniformLocation(physics_step_program, "planar");

    constraints_count = glGetUniformLocation(constraints_program, "count");
    constraints_rest_length = glGetUniformLocation(constraints_program, "restLength");
    constraints_relaxation = glGetUniformLocation(constraints_program, "relaxation");
    constraints_planar = glGetUniformLocation(constraints_program, "planar");

    morton_count = glGetUniformLocation(morton_program, "count");
    morton_depth = glGetUniformLocation(morton_program, "depth");
    radix_histogram_count = glGetUniformLocation(radix_histogram_program, "count");
    radix_histogram_shift = glGetUniformLocation(radix_histogram_program, "shift");
    radix_histogram_blocks = glGetUniformLocation(radix_histogram_program, "blockCount");
    radix_offsets_blocks = glGetUniformLocation(radix_offsets_program, "blockCount");
    radix_offsets_stage = glGetUniformLocation(radix_offsets_program, "stage");
    radix_scatter_count = glGetUniformLocation(radix_scatter_program, "count");
    radix_scatter_shift = glGetUniformLocation(radix_scatter_program, "shift");
    radix_scatter_blocks = glGetUniformLocation(radix_scatter_program, "blockCount");

    if (bbox_count < 0 || bbox_stage < 0 || bbox_block_count < 0 || step_count < 0 ||
        step_rest_length < 0 || step_spring_k < 0 || step_dampening_k < 0 || step_theta2 < 0 ||
        step_bh_force < 0 || step_softening < 0 || step_dt < 0 || step_inv_dt < 0 ||
        step_inv_mass < 0 || step_verlet_damping < 0 || step_max_step < 0 || step_planar < 0 ||
        constraints_count < 0 || constraints_rest_length < 0 || constraints_relaxation < 0 ||
        constraints_planar < 0 || morton_count < 0 || morton_depth < 0 ||
        radix_histogram_count < 0 || radix_histogram_shift < 0 || radix_histogram_blocks < 0 ||
        radix_offsets_blocks < 0 || radix_offsets_stage < 0 || radix_scatter_count < 0 ||
        radix_scatter_shift < 0 || radix_scatter_blocks < 0) {
        error = "One or more GPU compute uniforms are missing";
        shutdown();
        return false;
    }

    gl_compute::create_buffer(positions_buffer);
    gl_compute::create_buffer(previous_buffer);
    gl_compute::create_buffer(next_buffer);
    for (auto& buf : render_buffers) {
        gl_compute::create_buffer(buf);
    }
    gl_compute::create_buffer(adj_offsets_buffer);
    gl_compute::create_buffer(adj_neighbors_buffer);

    gl_compute::create_buffer(bbox_partials_buffer);
    gl_compute::ensure_buffer(bbox_partials_buffer, bbox_max_groups * 2 * sizeof(vec4_pod));
    gl_compute::create_buffer(bbox_bounds_buffer);
    gl_compute::ensure_buffer(bbox_bounds_buffer, 2 * sizeof(vec4_pod));

    gl_compute::create_buffer(sort_elements_a_buffer);
    gl_compute::create_buffer(sort_elements_b_buffer);
    gl_compute::create_buffer(sort_histogram_buffer);
    gl_compute::create_buffer(sort_offsets_buffer);
    gl_compute::create_buffer(sort_bin_totals_buffer);
    gl_compute::ensure_buffer(sort_bin_totals_buffer, 512 * sizeof(std::uint32_t));

    for (auto& buf : current_pos_staging) {
        gl_compute::create_buffer(buf);
        gl_compute::ensure_buffer(buf, sizeof(vec4_pod));
    }

    glGenQueries(2, step_queries.data());
    glGenQueries(2, tree_queries.data());

    if (!octree_.init(shader_dir)) {
        error = "Could not initialize GPU LBVH: " + octree_.error_message();
        shutdown();
        return false;
    }

    const GLenum gl_error = glGetError();
    if (gl_error != GL_NO_ERROR) {
        error = "OpenGL error during GPU physics init: " + std::to_string(gl_error);
        shutdown();
        return false;
    }
    return true;
}

auto gpu_physics::shutdown() -> void
{
    for (void*& fence : inflight_fences) {
        if (fence != nullptr) {
            glDeleteSync(static_cast<GLsync>(fence));
            fence = nullptr;
        }
    }
    if (step_queries[0] != 0) {
        glDeleteQueries(2, step_queries.data());
        step_queries = {};
    }
    if (tree_queries[0] != 0) {
        glDeleteQueries(2, tree_queries.data());
        tree_queries = {};
    }
    step_query_active = {};
    tree_query_active = {};
    frame_slot_ = 0;
    tree_query_slot_ = 0;

    gl_compute::destroy_buffer(positions_buffer);
    gl_compute::destroy_buffer(previous_buffer);
    gl_compute::destroy_buffer(next_buffer);
    for (auto& buf : render_buffers) {
        gl_compute::destroy_buffer(buf);
    }
    gl_compute::destroy_buffer(adj_offsets_buffer);
    gl_compute::destroy_buffer(adj_neighbors_buffer);
    gl_compute::destroy_buffer(bbox_partials_buffer);
    gl_compute::destroy_buffer(bbox_bounds_buffer);
    gl_compute::destroy_buffer(sort_elements_a_buffer);
    gl_compute::destroy_buffer(sort_elements_b_buffer);
    gl_compute::destroy_buffer(sort_histogram_buffer);
    gl_compute::destroy_buffer(sort_offsets_buffer);
    gl_compute::destroy_buffer(sort_bin_totals_buffer);
    for (auto& buf : current_pos_staging) {
        gl_compute::destroy_buffer(buf);
    }

    gl_compute::destroy_program(bbox_program);
    gl_compute::destroy_program(physics_step_program);
    gl_compute::destroy_program(constraints_program);
    gl_compute::destroy_program(morton_program);
    gl_compute::destroy_program(radix_histogram_program);
    gl_compute::destroy_program(radix_offsets_program);
    gl_compute::destroy_program(radix_scatter_program);
    octree_.shutdown();

    uploaded_topology_version = static_cast<std::uint64_t>(-1);
    dynamic_state_dirty = true;
    gpu_tree_ready_ = false;
    gpu_tree_count_ = 0;
    gpu_tree_build_ms_ = 0.0f;
    last_gpu_step_ms_ = 0.0f;
    current_pos_ = Vector3Zero();
    has_current_pos_ = false;
}

auto gpu_physics::memory_bytes() const -> size_t
{
    return positions_buffer.capacity + previous_buffer.capacity + next_buffer.capacity +
        render_buffers[0].capacity + render_buffers[1].capacity + render_buffers[2].capacity +
        adj_offsets_buffer.capacity + adj_neighbors_buffer.capacity +
        bbox_partials_buffer.capacity + bbox_bounds_buffer.capacity +
        sort_elements_a_buffer.capacity + sort_elements_b_buffer.capacity +
        sort_histogram_buffer.capacity + sort_offsets_buffer.capacity +
        sort_bin_totals_buffer.capacity + current_pos_staging[0].capacity +
        current_pos_staging[1].capacity;
}

auto gpu_physics::octree_memory_bytes() const -> size_t
{
    return octree_.memory_bytes();
}

auto gpu_physics::ensure_uploaded(cpu_spring_system& mass_springs) -> bool
{
    const size_t count = mass_springs.positions.size();
    if (mass_springs.previous_positions.size() != count) {
        error = "GPU physics position arrays do not match the graph";
        return false;
    }

    if (uploaded_topology_version != mass_springs.topology_version) {
        mass_springs.ensure_adjacency();
        gl_compute::upload_buffer(adj_offsets_buffer, mass_springs.adj_offsets.data(),
                                  mass_springs.adj_offsets.size() * sizeof(u32));
        gl_compute::upload_buffer(adj_neighbors_buffer, mass_springs.adj_neighbors.data(),
                                  mass_springs.adj_neighbors.size() * sizeof(u32));
        uploaded_topology_version = mass_springs.topology_version;
        dynamic_state_dirty = true;
    }

    if (dynamic_state_dirty) {
        transfer_scratch_.resize(count);
        for (size_t i = 0; i < count; ++i) {
            const Vector3& p = mass_springs.positions[i];
            transfer_scratch_[i] = {p.x, p.y, p.z, 0.0f};
        }
        gl_compute::upload_buffer(positions_buffer, transfer_scratch_.data(),
                                  count * sizeof(vec4_pod));

        for (size_t i = 0; i < count; ++i) {
            const Vector3& p = mass_springs.previous_positions[i];
            transfer_scratch_[i] = {p.x, p.y, p.z, 0.0f};
        }
        gl_compute::upload_buffer(previous_buffer, transfer_scratch_.data(),
                                  count * sizeof(vec4_pod));
        gl_compute::ensure_buffer(next_buffer, count * sizeof(vec4_pod));
        dynamic_state_dirty = false;
    }
    return true;
}

auto gpu_physics::poll_tree_timer() -> void
{
    for (int i = 0; i < 2; ++i) {
        if (!tree_query_active[i]) {
            continue;
        }
        GLuint available = 0;
        glGetQueryObjectuiv(tree_queries[i], GL_QUERY_RESULT_AVAILABLE, &available);
        if (available != 0) {
            GLuint64 elapsed_ns = 0;
            glGetQueryObjectui64v(tree_queries[i], GL_QUERY_RESULT, &elapsed_ns);
            gpu_tree_build_ms_ = static_cast<float>(static_cast<double>(elapsed_ns) * 1.0e-6);
            octree_.set_total_ms(gpu_tree_build_ms_);
            tree_query_active[i] = false;
        }
    }
    octree_.poll_stats();
}

auto gpu_physics::sort_morton_gpu(const size_t count, const int depth) -> unsigned int
{
    const unsigned int elements = static_cast<unsigned int>(count);
    const unsigned int blocks = (elements + sort_block_size - 1u) / sort_block_size;
    const size_t element_bytes = count * sort_element_bytes;
    const size_t histogram_bytes = static_cast<size_t>(blocks) * 256u * sizeof(std::uint32_t);

    gl_compute::ensure_buffer(sort_elements_a_buffer, element_bytes);
    gl_compute::ensure_buffer(sort_elements_b_buffer, element_bytes);
    gl_compute::ensure_buffer(sort_histogram_buffer, histogram_bytes);
    gl_compute::ensure_buffer(sort_offsets_buffer, histogram_bytes);

    // Stage 0: GPU parallel AABB reduction directly from positions_buffer.
    const unsigned int bbox_groups = std::min(bbox_max_groups, (elements + 255u) / 256u);
    glUseProgram(bbox_program);
    glUniform1i(bbox_count, static_cast<int>(elements));
    glUniform1i(bbox_stage, 0);
    glUniform1i(bbox_block_count, static_cast<int>(bbox_groups));
    gl_compute::bind_buffer(0, positions_buffer);
    gl_compute::bind_buffer(1, bbox_partials_buffer);
    gl_compute::bind_buffer(2, bbox_bounds_buffer);
    gl_compute::dispatch_groups(bbox_program, bbox_groups);

    glUniform1i(bbox_stage, 1);
    gl_compute::dispatch_groups(bbox_program, 1);

    // Stage 1: Branchless 30-bit Morton encoding into uvec2(code, mass_id).
    glUseProgram(morton_program);
    glUniform1i(morton_count, static_cast<int>(elements));
    glUniform1i(morton_depth, depth);
    gl_compute::bind_buffer(0, positions_buffer);
    gl_compute::bind_buffer(1, sort_elements_a_buffer);
    gl_compute::bind_buffer(2, bbox_bounds_buffer);
    gl_compute::dispatch(morton_program, elements, 128);

    // Stage 2: 8-bit LSD radix sort (3 passes for depth<=8, 4 passes for depth 9..10).
    unsigned int src = sort_elements_a_buffer.id;
    unsigned int dst = sort_elements_b_buffer.id;
    const int total_bits = 3 * depth;

    for (int shift = 0; shift < total_bits; shift += 8) {
        glUseProgram(radix_histogram_program);
        glUniform1i(radix_histogram_count, static_cast<int>(elements));
        glUniform1i(radix_histogram_shift, shift);
        glUniform1i(radix_histogram_blocks, static_cast<int>(blocks));
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, src);
        gl_compute::bind_buffer(1, sort_histogram_buffer);
        gl_compute::dispatch_groups(radix_histogram_program, blocks);

        glUseProgram(radix_offsets_program);
        glUniform1i(radix_offsets_blocks, static_cast<int>(blocks));
        glUniform1i(radix_offsets_stage, 0);
        gl_compute::bind_buffer(0, sort_histogram_buffer);
        gl_compute::bind_buffer(1, sort_offsets_buffer);
        gl_compute::bind_buffer(2, sort_bin_totals_buffer);
        gl_compute::dispatch_groups(radix_offsets_program, 256);

        glUniform1i(radix_offsets_stage, 1);
        gl_compute::dispatch_groups(radix_offsets_program, 1);

        glUseProgram(radix_scatter_program);
        glUniform1i(radix_scatter_count, static_cast<int>(elements));
        glUniform1i(radix_scatter_shift, shift);
        glUniform1i(radix_scatter_blocks, static_cast<int>(blocks));
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, src);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, dst);
        gl_compute::bind_buffer(2, sort_offsets_buffer);
        gl_compute::bind_buffer(3, sort_bin_totals_buffer);
        gl_compute::dispatch_groups(radix_scatter_program, blocks);

        std::swap(src, dst);
    }

    return src;
}

auto gpu_physics::build_tree(cpu_spring_system& mass_springs, const simulation_settings& cfg)
    -> bool
{
    if (!ok()) {
        return false;
    }
    const size_t count = mass_springs.positions.size();
    if (count == 0) {
        gpu_tree_ready_ = false;
        gpu_tree_count_ = 0;
        return true;
    }
    if (!ensure_uploaded(mass_springs)) {
        return false;
    }

    poll_tree_timer();

    const int qslot = tree_query_slot_;
    const bool start_query = !tree_query_active[qslot];
    if (start_query) {
        glBeginQuery(GL_TIME_ELAPSED, tree_queries[qslot]);
    }

    const int depth = std::clamp(cfg.max_depth, 6, octree::MAX_DEPTH_LIMIT);
    const unsigned int sorted_buffer = sort_morton_gpu(count, depth);

    if (!octree_.build(sorted_buffer, positions_buffer.id, count, cfg)) {
        if (start_query) {
            glEndQuery(GL_TIME_ELAPSED);
        }
        error = "GPU LBVH build failed: " + octree_.error_message();
        return false;
    }

    if (start_query) {
        glEndQuery(GL_TIME_ELAPSED);
        tree_query_active[qslot] = true;
        tree_query_slot_ = 1 - qslot;
    }

    gpu_tree_count_ = count;
    gpu_tree_ready_ = true;
    return true;
}

auto gpu_physics::step(cpu_spring_system& mass_springs, const simulation_settings& cfg,
                       const float dt, const bool solve_constraints, const size_t current_index,
                       const bool need_cpu_readback, const unsigned int busy_vbo_a,
                       const unsigned int busy_vbo_b, gpu_render_publish& publish_out) -> bool
{
    publish_out = {};
    if (!ok() || !gpu_tree_ready_) {
        error = "GPU LBVH is not ready";
        return false;
    }
    const size_t count = mass_springs.positions.size();
    if (count == 0) {
        return true;
    }
    if (gpu_tree_count_ != count) {
        error = "GPU LBVH does not match the graph size";
        return false;
    }
    if (!ensure_uploaded(mass_springs)) {
        return false;
    }

    poll_tree_timer();

    const int slot = frame_slot_;
    if (inflight_fences[slot] != nullptr) {
        glClientWaitSync(static_cast<GLsync>(inflight_fences[slot]), GL_SYNC_FLUSH_COMMANDS_BIT,
                         1'000'000'000ULL);
        glDeleteSync(static_cast<GLsync>(inflight_fences[slot]));
        inflight_fences[slot] = nullptr;

        if (step_query_active[slot]) {
            GLuint64 elapsed_ns = 0;
            glGetQueryObjectui64v(step_queries[slot], GL_QUERY_RESULT, &elapsed_ns);
            last_gpu_step_ms_ = static_cast<float>(static_cast<double>(elapsed_ns) * 1.0e-6);
            step_query_active[slot] = false;
        }

        vec4_pod staged{};
        gl_compute::read_buffer(current_pos_staging[slot], &staged, sizeof(staged));
        current_pos_ = Vector3{staged.x, staged.y, staged.z};
        has_current_pos_ = true;
    }

    const unsigned int ucount = static_cast<unsigned int>(count);
    const int planar = cfg.planar_graph ? 1 : 0;
    const float safe_dt = std::max(dt, 1e-6f);
    const float safe_mass = std::max(cfg.mass, 1e-6f);
    const float safe_softening = std::max(cfg.softening, 1e-6f);
    last_dt_ = safe_dt;

    gl_compute::ensure_buffer(next_buffer, count * sizeof(vec4_pod));

    glBeginQuery(GL_TIME_ELAPSED, step_queries[slot]);

    // 1. Fused springs + stackless LBVH Barnes-Hut repulsion + Verlet integration (1 dispatch).
    glUseProgram(physics_step_program);
    glUniform1i(step_count, static_cast<int>(count));
    glUniform1f(step_rest_length, cfg.rest_length);
    glUniform1f(step_spring_k, cfg.spring_k);
    glUniform1f(step_dampening_k, cfg.dampening_k);
    glUniform1f(step_theta2, cfg.theta * cfg.theta);
    glUniform1f(step_bh_force, cfg.bh_force);
    glUniform1f(step_softening, safe_softening);
    glUniform1f(step_dt, safe_dt);
    glUniform1f(step_inv_dt, 1.0f / safe_dt);
    glUniform1f(step_inv_mass, 1.0f / safe_mass);
    glUniform1f(step_verlet_damping, cfg.verlet_dampening);
    glUniform1f(step_max_step, cfg.max_step);
    glUniform1i(step_planar, planar);
    gl_compute::bind_buffer(0, positions_buffer);
    gl_compute::bind_buffer(1, previous_buffer);
    gl_compute::bind_buffer(2, next_buffer);
    gl_compute::bind_buffer(3, adj_offsets_buffer);
    gl_compute::bind_buffer(4, adj_neighbors_buffer);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, octree_.nodes());
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, octree_.order());
    gl_compute::dispatch(physics_step_program, ucount, 128);

    // 3-buffer rotation: prev <- curr, curr <- next, next <- old prev.
    {
        gpu_buffer old_prev = previous_buffer;
        previous_buffer = positions_buffer;
        positions_buffer = next_buffer;
        next_buffer = old_prev;
    }

    // 2. CSR Jacobi distance constraints (1 dispatch per iteration).
    if (solve_constraints && !mass_springs.springs.empty()) {
        glUseProgram(constraints_program);
        glUniform1i(constraints_count, static_cast<int>(count));
        glUniform1f(constraints_rest_length, cfg.rest_length);
        glUniform1f(constraints_relaxation, cfg.constraint_relaxation);
        glUniform1i(constraints_planar, planar);
        gl_compute::bind_buffer(2, adj_offsets_buffer);
        gl_compute::bind_buffer(3, adj_neighbors_buffer);

        const int iterations = std::max(1, cfg.constraint_iterations);
        for (int iteration = 0; iteration < iterations; ++iteration) {
            gl_compute::bind_buffer(0, positions_buffer);
            gl_compute::bind_buffer(1, next_buffer);
            gl_compute::dispatch(constraints_program, ucount, 128);
            std::swap(positions_buffer, next_buffer);
        }
    }

    glUseProgram(0);

    // 3. Stage the 16-byte current-state position for camera lock.
    const size_t clamped_idx = std::min(current_index, count - 1);
    gl_compute::copy_buffer(positions_buffer, current_pos_staging[slot], sizeof(vec4_pod),
                            clamped_idx * sizeof(vec4_pod), 0);

    // 4. GPU-to-GPU copy into a free triple-buffered render VBO (zero PCIe traffic).
    gpu_buffer* target_vbo = &render_buffers[0];
    for (auto& buf : render_buffers) {
        if (buf.id != busy_vbo_a && buf.id != busy_vbo_b) {
            target_vbo = &buf;
            break;
        }
    }
    const size_t pos_bytes = count * sizeof(vec4_pod);
    gl_compute::ensure_buffer(*target_vbo, pos_bytes);
    gl_compute::copy_buffer(positions_buffer, *target_vbo, pos_bytes);

    glEndQuery(GL_TIME_ELAPSED);
    step_query_active[slot] = true;

    inflight_fences[slot] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    publish_out.vbo_id = target_vbo->id;
    publish_out.count = count;
    publish_out.fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();

    frame_slot_ = 1 - slot;

    if (need_cpu_readback) {
        transfer_scratch_.resize(count);
        gl_compute::read_buffer(positions_buffer, transfer_scratch_.data(), pos_bytes);
        for (size_t i = 0; i < count; ++i) {
            const vec4_pod& v = transfer_scratch_[i];
            mass_springs.positions[i] = Vector3{v.x, v.y, v.z};
        }
    }
    return true;
}

auto gpu_physics::mark_state_dirty() -> void
{
    dynamic_state_dirty = true;
}

auto gpu_physics::sync_to_cpu(cpu_spring_system& mass_springs) -> bool
{
    const size_t count = mass_springs.positions.size();
    if (count == 0 || positions_buffer.capacity == 0 || dynamic_state_dirty) {
        return true;
    }
    if (mass_springs.previous_positions.size() != count ||
        mass_springs.velocities.size() != count) {
        error = "GPU physics velocity arrays do not match the graph";
        return false;
    }

    const size_t bytes = count * sizeof(vec4_pod);
    transfer_scratch_.resize(count);

    gl_compute::read_buffer(positions_buffer, transfer_scratch_.data(), bytes);
    for (size_t i = 0; i < count; ++i) {
        const vec4_pod& v = transfer_scratch_[i];
        mass_springs.positions[i] = Vector3{v.x, v.y, v.z};
    }

    gl_compute::read_buffer(previous_buffer, transfer_scratch_.data(), bytes);
    const float inv_dt = 1.0f / std::max(last_dt_, 1e-6f);
    for (size_t i = 0; i < count; ++i) {
        const vec4_pod& v = transfer_scratch_[i];
        const Vector3 prev{v.x, v.y, v.z};
        mass_springs.previous_positions[i] = prev;
        mass_springs.velocities[i] = Vector3Scale(mass_springs.positions[i] - prev, inv_dt);
    }
    return true;
}
