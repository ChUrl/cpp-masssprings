#ifndef PHYSICS_HPP_
#define PHYSICS_HPP_

#include "config.hpp"
#include "cpu_spring_system.hpp"
#include "memory_usage.hpp"
#include "util.hpp"

#include <array>
#include <atomic>
#include <mutex>
#include <queue>
#include <raylib.h>
#include <raymath.h>
#include <thread>
#include <variant>
#include <vector>

class gpu_context;

class cpu_layout_engine
{
    struct add_mass
    {};

    struct add_spring
    {
        size_t a;
        size_t b;
    };

    struct bulk_add
    {
        size_t num_masses;
        std::vector<spring> springs;
    };

    struct clear_graph
    {};

    using command = std::variant<add_mass, add_spring, bulk_add, clear_graph>;

    struct physics_state
    {
#ifdef TRACY
        TracyLockable(std::mutex, command_mtx);
#else
        std::mutex command_mtx;
#endif
        std::queue<command> pending_commands;

#ifdef TRACY
        TracyLockable(std::mutex, data_mtx);
#else
        std::mutex data_mtx;
#endif
        Vector3 mass_center = Vector3Zero();
        int ups = 0;
        size_t mass_count = 0;              // For debug
        size_t spring_count = 0;            // For debug
        float step_ms = 0.0f;               // For debug: smoothed physics compute time
        float build_ms = 0.0f;              // For debug: snapshot + task submission
        float tree_ms = 0.0f;               // For debug: actual octree build wall time
        float tree_cpu_ms = 0.0f;           // For debug: actual octree build CPU time
        float wait_ms = 0.0f;               // For debug: waiting for the async octree build
        size_t tree_nodes = 0;              // For debug: nodes in the last built tree
        size_t tree_children = 0;           // For debug: child entries in the last built tree
        std::array<float, 6> tree_stages{}; // For debug: bbox/morton/sort/leaves/levels/flatten
        float spring_ms = 0.0f;             // For debug: constraint solve
        float repulsion_ms = 0.0f;          // For debug: springs + Barnes-Hut
        float gpu_step_ms = 0.0f;           // For debug: full GPU step upload/dispatch/readback
        float integrate_ms = 0.0f;          // For debug: integration
        std::vector<Vector3> masses;        // Non-blocking CPU mailbox read by renderer
        bool data_ready = false;

        // Zero-copy GPU position VBO handoff (shared GL context).
        unsigned int gpu_vbo_id = 0;
        size_t gpu_vbo_count = 0;
        void* gpu_vbo_fence = nullptr; // GLsync signaled when gpu_vbo_id is ready to draw
        bool gpu_vbo_ready = false;
        unsigned int renderer_vbo_id = 0; // VBO currently bound by the render thread
        Vector3 current_mass_pos = Vector3Zero();
        bool has_current_mass_pos = false;

        // Atomic inputs from main thread for GPU staging / lazy CPU readback.
        std::atomic<size_t> current_index{0};
        std::atomic<bool> need_cpu_positions{false};

        std::atomic<bool> running{true};

        // Tracked memory published by the physics thread.
        std::atomic<size_t> cpu_physics_bytes{0};
        std::atomic<size_t> octree_bytes{0};
        std::atomic<size_t> readback_bytes{0};
        std::atomic<size_t> gpu_physics_bytes{0};
        std::atomic<size_t> gpu_octree_bytes{0};
    };

private:
    threadpool thread_pool;
    gpu_context* gpu = nullptr;
    std::thread physics;

public:
    physics_state state;

public:
    explicit cpu_layout_engine(const threadpool _thread_pool = std::nullopt,
                               gpu_context* _gpu = nullptr)
        : thread_pool(_thread_pool), gpu(_gpu),
          physics(physics_thread, std::ref(state), thread_pool, _gpu)
    {}

    NO_COPY_NO_MOVE(cpu_layout_engine);

    ~cpu_layout_engine()
    {
        state.running = false;
        physics.join();
    }

private:
    static auto set_octree_pool_thread_name(size_t idx) -> void;

    static auto physics_thread(physics_state& state, threadpool thread_pool, gpu_context* gpu)
        -> void;

public:
    [[nodiscard]] auto get_thread_pool() const -> threadpool
    {
        return thread_pool;
    }

    [[nodiscard]] auto memory_usage() const -> ::memory_usage
    {
        ::memory_usage usage;
        usage.physics_cpu = state.cpu_physics_bytes.load(std::memory_order_relaxed);
        usage.physics_octree = state.octree_bytes.load(std::memory_order_relaxed);
        usage.physics_readback = state.readback_bytes.load(std::memory_order_relaxed);
        usage.gpu_physics = state.gpu_physics_bytes.load(std::memory_order_relaxed);
        usage.gpu_octree = state.gpu_octree_bytes.load(std::memory_order_relaxed);
        return usage;
    }

    auto clear_cmd() -> void;
    auto add_mass_cmd() -> void;
    auto add_spring_cmd(size_t a, size_t b) -> void;
    auto add_mass_springs_cmd(size_t num_masses, const std::vector<spring>& springs) -> void;
};

#endif
