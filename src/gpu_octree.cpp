#include "gpu_octree.hpp"
#include "gl_compute.hpp"

#include <cstdint>

namespace
{
constexpr size_t node_bytes = 32;
constexpr size_t box_bytes = 32;
} // namespace

gpu_octree::~gpu_octree()
{
    shutdown();
}

auto gpu_octree::init(const std::string& shader_dir) -> bool
{
    shutdown();
    if (!gl_compute::compile_program(shader_dir + "/lbvh_leaves.comp", leaves_program, error) ||
        !gl_compute::compile_program(shader_dir + "/lbvh_topology.comp", topology_program, error) ||
        !gl_compute::compile_program(shader_dir + "/lbvh_ropes.comp", ropes_program, error) ||
        !gl_compute::compile_program(shader_dir + "/lbvh_propagate.comp", propagate_program,
                                     error)) {
        shutdown();
        return false;
    }

    leaves_count = glGetUniformLocation(leaves_program, "count");
    leaves_mass = glGetUniformLocation(leaves_program, "mass");
    topology_count = glGetUniformLocation(topology_program, "count");
    ropes_node_count = glGetUniformLocation(ropes_program, "nodeCount");
    propagate_count = glGetUniformLocation(propagate_program, "count");

    if (leaves_count < 0 || leaves_mass < 0 || topology_count < 0 || ropes_node_count < 0 ||
        propagate_count < 0) {
        error = "One or more GPU LBVH uniforms are missing";
        shutdown();
        return false;
    }

    gl_compute::create_buffer(nodes_buffer);
    gl_compute::create_buffer(order_buffer);
    gl_compute::create_buffer(boxes_buffer);
    gl_compute::create_buffer(parents_buffer);
    gl_compute::create_buffer(visited_buffer);
    for (auto& buf : center_staging) {
        gl_compute::create_buffer(buf);
        gl_compute::ensure_buffer(buf, sizeof(Vector3));
    }
    return true;
}

auto gpu_octree::shutdown() -> void
{
    for (void*& fence : center_fences) {
        if (fence != nullptr) {
            glDeleteSync(static_cast<GLsync>(fence));
            fence = nullptr;
        }
    }
    for (auto& buf : center_staging) {
        gl_compute::destroy_buffer(buf);
    }
    gl_compute::destroy_buffer(nodes_buffer);
    gl_compute::destroy_buffer(order_buffer);
    gl_compute::destroy_buffer(boxes_buffer);
    gl_compute::destroy_buffer(parents_buffer);
    gl_compute::destroy_buffer(visited_buffer);

    gl_compute::destroy_program(leaves_program);
    gl_compute::destroy_program(topology_program);
    gl_compute::destroy_program(ropes_program);
    gl_compute::destroy_program(propagate_program);

    node_count_ = 0;
    child_count_ = 0;
    center_ = Vector3Zero();
    center_slot = 0;
}

auto gpu_octree::poll_stats() -> void
{
    for (int i = 0; i < 2; ++i) {
        if (center_fences[i] == nullptr) {
            continue;
        }
        const GLenum status = glClientWaitSync(static_cast<GLsync>(center_fences[i]), 0, 0);
        if (status == GL_ALREADY_SIGNALED || status == GL_CONDITION_SATISFIED) {
            gl_compute::read_buffer(center_staging[i], &center_, sizeof(Vector3));
            glDeleteSync(static_cast<GLsync>(center_fences[i]));
            center_fences[i] = nullptr;
        }
    }
}

auto gpu_octree::build(const unsigned int sorted_buffer, const unsigned int positions_buffer,
                       const size_t mass_count, const simulation_settings& cfg) -> bool
{
    if (!ok()) {
        error = "GPU LBVH is not initialized";
        return false;
    }
    if (mass_count == 0) {
        node_count_ = 0;
        child_count_ = 0;
        center_ = Vector3Zero();
        return true;
    }

    poll_stats();

    const size_t total_nodes = 2 * mass_count - 1;
    const size_t internal_nodes = mass_count - 1;

    gl_compute::ensure_buffer(nodes_buffer, total_nodes * node_bytes);
    gl_compute::ensure_buffer(order_buffer, mass_count * sizeof(std::uint32_t));
    gl_compute::ensure_buffer(boxes_buffer, total_nodes * box_bytes);
    gl_compute::ensure_buffer(parents_buffer, total_nodes * sizeof(std::int32_t));
    gl_compute::ensure_buffer(visited_buffer, std::max<size_t>(1, internal_nodes) * sizeof(std::uint32_t));

    // 1. Write leaf nodes [N-1 .. 2N-2], Morton order, leaf boxes, and zero visited[].
    glUseProgram(leaves_program);
    glUniform1i(leaves_count, static_cast<int>(mass_count));
    glUniform1f(leaves_mass, cfg.mass);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, sorted_buffer);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, positions_buffer);
    gl_compute::bind_buffer(2, nodes_buffer);
    gl_compute::bind_buffer(3, order_buffer);
    gl_compute::bind_buffer(4, boxes_buffer);
    gl_compute::bind_buffer(5, parents_buffer);
    gl_compute::bind_buffer(6, visited_buffer);
    gl_compute::dispatch(leaves_program, static_cast<unsigned int>(mass_count), 128);

    if (mass_count > 1) {
        // 2. Karras (2012) binary radix tree topology (zero atomics).
        glUseProgram(topology_program);
        glUniform1i(topology_count, static_cast<int>(mass_count));
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, sorted_buffer);
        gl_compute::bind_buffer(1, nodes_buffer);
        gl_compute::bind_buffer(2, parents_buffer);
        gl_compute::dispatch(topology_program, static_cast<unsigned int>(internal_nodes), 128);

        // 3. Stackless escape pointers (ropes) for all 2N - 1 nodes (zero atomics).
        glUseProgram(ropes_program);
        glUniform1i(ropes_node_count, static_cast<int>(total_nodes));
        gl_compute::bind_buffer(0, nodes_buffer);
        gl_compute::bind_buffer(1, parents_buffer);
        gl_compute::dispatch(ropes_program, static_cast<unsigned int>(total_nodes), 128);

        // 4. Bottom-up tight AABB + mass/center-of-mass reduction.
        glUseProgram(propagate_program);
        glUniform1i(propagate_count, static_cast<int>(mass_count));
        gl_compute::bind_buffer(0, nodes_buffer);
        gl_compute::bind_buffer(1, boxes_buffer);
        gl_compute::bind_buffer(2, parents_buffer);
        gl_compute::bind_buffer(3, visited_buffer);
        gl_compute::dispatch(propagate_program, static_cast<unsigned int>(mass_count), 128);
    }

    // Stage the 12-byte root center of mass (root is always nodes[0]) asynchronously.
    const int slot = center_slot;
    if (center_fences[slot] == nullptr) {
        gl_compute::copy_buffer(nodes_buffer, center_staging[slot], sizeof(Vector3), 0, 0);
        center_fences[slot] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        center_slot = 1 - slot;
    }

    node_count_ = total_nodes;
    child_count_ = 2 * internal_nodes;
    return true;
}
