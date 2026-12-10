#include "cpu_layout_engine.hpp"
#include "config.hpp"
#include "cpu_spring_system.hpp"
#include "gpu_context.hpp"
#include "gpu_physics.hpp"
#include "octree.hpp"
#include "settings.hpp"
#include "util.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <raylib.h>
#include <raymath.h>
#include <utility>
#include <vector>

namespace
{
auto next_unit_signed(u32& rng) -> float
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return static_cast<float>(static_cast<i32>(rng)) * (1.0f / 2147483648.0f);
}
} // namespace

auto cpu_layout_engine::set_octree_pool_thread_name(size_t idx) -> void
{
    BS::this_thread::set_os_thread_name(std::format("octree-{}", idx));
}

auto cpu_layout_engine::physics_thread(physics_state& state, const threadpool thread_pool,
                                       gpu_context* gpu) -> void
{
    cpu_spring_system mass_springs;

    BS::this_thread::set_os_thread_name("physics");

    bool gpu_ready = false;
    gpu_physics gpu_engine;
    if (gpu != nullptr && gpu->ok()) {
        gpu_ready = gpu->make_current();
        if (gpu_ready) {
            infoln("GPU compute context active on physics thread: {}",
                   gpu::runtime_status().version);
            if (!gpu_engine.init("shader/compute")) {
                warnln("Could not initialize GPU repulsion: {}", gpu_engine.error_message());
                gpu_ready = false;
            } else {
                infoln("GPU physics compute shaders ready.");
            }
        } else {
            warnln("Could not activate GPU compute context: {}", gpu::runtime_status().error);
        }
    } else {
        infoln("No GPU compute context available; using the CPU pipeline.");
    }

    if (!gpu_ready && get_settings().gpu_physics) {
        simulation_settings settings = get_settings();
        settings.gpu_physics = false;
        set_settings(settings);
    }

    BS::thread_pool<> octree_thread(1, set_octree_pool_thread_name);
    std::future<void> octree_future;
    octree tree_buffer;
    size_t last_mass_count = 0;

    const auto visitor = overloads{
        [&](const struct add_mass&) { mass_springs.add_mass(); },
        [&](const struct add_spring& as) { mass_springs.add_spring(as.a, as.b); },
        [&](const struct bulk_add& ba)
        { mass_springs.add_mass_springs(ba.num_masses, ba.springs); },
        [&](const struct clear_graph&) { mass_springs.clear(); },
    };

    std::chrono::time_point last = std::chrono::high_resolution_clock::now();
    std::chrono::duration<double> physics_accumulator(0);
    std::chrono::duration<double> ups_accumulator(0);
    int loop_iterations = 0;

    const auto elapsed_ms = [](const std::chrono::high_resolution_clock::time_point start)
    {
        return std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() -
                                                         start)
            .count();
    };

    size_t step_index = 0;
    float build_ms = 0.0f;
    float tree_ms = 0.0f;
    float tree_cpu_ms = 0.0f;
    float wait_ms = 0.0f;
    float spring_ms = 0.0f;
    float repulsion_ms = 0.0f;
    float gpu_step_ms = 0.0f;
    float integrate_ms = 0.0f;

    bool last_gpu_selected = false;
    bool gpu_was_active = false;
    bool using_gpu_tree = false;

    bool last_planar = get_settings().planar_graph;
    std::vector<float> planar_saved_z;
    std::uint64_t planar_saved_topology = 0;
    u32 planar_rng = 0x9E3779B9u;

    const auto publish_tracked_memory = [&]
    {
        state.cpu_physics_bytes.store(mass_springs.memory_bytes(), std::memory_order_relaxed);
        state.octree_bytes.store(mass_springs.tree.memory_bytes() + tree_buffer.memory_bytes(),
                                 std::memory_order_relaxed);
        state.gpu_physics_bytes.store(gpu_engine.memory_bytes(), std::memory_order_relaxed);
        state.gpu_octree_bytes.store(gpu_engine.octree_memory_bytes(), std::memory_order_relaxed);
    };

    const auto clear_gpu_vbo_locked = [&]
    {
        if (state.gpu_vbo_fence != nullptr) {
            gpu_physics::delete_sync(state.gpu_vbo_fence);
            state.gpu_vbo_fence = nullptr;
        }
        if (state.gpu_vbo_id != 0) {
            state.gpu_vbo_id = 0;
            state.gpu_vbo_count = 0;
            state.gpu_vbo_ready = true;
        }
    };

    while (state.running.load(std::memory_order_relaxed)) {
#ifdef TRACY
        FrameMarkStart("PhysicsThread");
#endif

        const std::chrono::time_point now = std::chrono::high_resolution_clock::now();
        const std::chrono::duration<double> deltatime = now - last;
        physics_accumulator += deltatime;
        ups_accumulator += deltatime;
        last = now;

        const simulation_settings cfg = get_settings();
        mass_springs.cfg = cfg;

        const bool gpu_selected = gpu_ready && cfg.gpu_physics;
        gpu::set_active(gpu_selected);

        if (gpu_selected != last_gpu_selected) {
            infoln("Physics backend: {}.", gpu_selected ? "GPU" : "CPU");
            last_gpu_selected = gpu_selected;
        }

        bool state_mutated = false;
        if (gpu_selected && !gpu_was_active) {
            gpu_engine.mark_state_dirty();
        } else if (!gpu_selected && gpu_was_active) {
            gpu_engine.sync_to_cpu(mass_springs);
            if (mass_springs.tree.empty() && !mass_springs.positions.empty()) {
                octree::build_octree_morton(mass_springs.tree, mass_springs.positions, thread_pool,
                                            cfg);
            }
            state_mutated = true;
        }
        gpu_was_active = gpu_selected;

        if (cfg.planar_graph != last_planar) {
            if (octree_future.valid()) {
                octree_future.wait();
                octree_future = std::future<void>{};
            }
            tree_buffer.clear();

            if (gpu_was_active && !mass_springs.positions.empty()) {
                gpu_engine.sync_to_cpu(mass_springs);
            }

            if (cfg.planar_graph) {
                planar_saved_topology = mass_springs.topology_version;
                planar_saved_z.resize(mass_springs.positions.size());
                for (size_t i = 0; i < mass_springs.positions.size(); ++i) {
                    planar_saved_z[i] = mass_springs.positions[i].z;
                    mass_springs.positions[i].z = 0.0f;
                }
                for (Vector3& position : mass_springs.previous_positions) {
                    position.z = 0.0f;
                }
                for (Vector3& velocity : mass_springs.velocities) {
                    velocity.z = 0.0f;
                }
            } else {
                if (planar_saved_z.size() == mass_springs.positions.size() &&
                    planar_saved_topology == mass_springs.topology_version) {
                    for (size_t i = 0; i < mass_springs.positions.size(); ++i) {
                        mass_springs.positions[i].z = planar_saved_z[i];
                        mass_springs.previous_positions[i].z = planar_saved_z[i];
                    }
                } else if (!mass_springs.positions.empty()) {
                    float min_x = mass_springs.positions[0].x;
                    float max_x = min_x;
                    float min_y = mass_springs.positions[0].y;
                    float max_y = min_y;
                    for (const Vector3& position : mass_springs.positions) {
                        min_x = std::min(min_x, position.x);
                        max_x = std::max(max_x, position.x);
                        min_y = std::min(min_y, position.y);
                        max_y = std::max(max_y, position.y);
                    }
                    const float z_scale =
                        std::max(1.0f, std::max(max_x - min_x, max_y - min_y) * 0.15f);
                    for (size_t i = 0; i < mass_springs.positions.size(); ++i) {
                        const float z = next_unit_signed(planar_rng) * z_scale;
                        mass_springs.positions[i].z = z;
                        mass_springs.previous_positions[i].z = z;
                        mass_springs.velocities[i].z = 0.0f;
                    }
                }
                planar_saved_z.clear();
            }
            mass_springs.tree.clear();
            last_mass_count = 0;
            if (gpu_was_active) {
                gpu_engine.mark_state_dirty();
            }
            last_planar = cfg.planar_graph;
            state_mutated = true;
        }

        const float timestep = 1.0f / std::max(1.0f, cfg.target_ups);
        physics_accumulator = std::min(physics_accumulator, std::chrono::duration<double>(0.25));

        bool had_commands = false;
        {
#ifdef TRACY
            std::lock_guard<LockableBase(std::mutex)> lock(state.command_mtx);
#else
            std::lock_guard<std::mutex> lock(state.command_mtx);
#endif
            had_commands = !state.pending_commands.empty();
            if (gpu_was_active && had_commands) {
                gpu_engine.sync_to_cpu(mass_springs);
            }
            while (!state.pending_commands.empty()) {
                command& cmd = state.pending_commands.front();
                cmd.visit(visitor);
                state.pending_commands.pop();
            }
            if (gpu_was_active && had_commands) {
                gpu_engine.mark_state_dirty();
            }
        }
        if (had_commands) {
            state_mutated = true;
        }

        if (mass_springs.positions.empty()) {
            publish_tracked_memory();
            if (state_mutated) {
#ifdef TRACY
                std::lock_guard<LockableBase(std::mutex)> lock(state.data_mtx);
#else
                std::lock_guard<std::mutex> lock(state.data_mtx);
#endif
                clear_gpu_vbo_locked();
                state.masses.clear();
                state.mass_count = 0;
                state.spring_count = 0;
                state.mass_center = Vector3Zero();
                state.has_current_mass_pos = false;
                state.data_ready = true;
                state.readback_bytes.store(state.masses.capacity() * sizeof(Vector3),
                                           std::memory_order_relaxed);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }

        bool stepped = false;
        bool gpu_tree_rebuilt = false;
        gpu_render_publish gpu_pub{};
        const bool need_cpu_positions = state.need_cpu_positions.load(std::memory_order_relaxed);
        const size_t current_idx = state.current_index.load(std::memory_order_relaxed);
        const auto step_start = std::chrono::high_resolution_clock::now();

        if (physics_accumulator.count() >= timestep) {
            auto stage_start = std::chrono::high_resolution_clock::now();

            const size_t position_count = mass_springs.positions.size();
            const bool size_changed = last_mass_count != position_count;
            ++step_index;

            if (gpu_selected) {
                const bool tree_due = size_changed ||
                    !gpu_engine.gpu_tree_matches(position_count) ||
                    step_index % static_cast<size_t>(std::max(1, cfg.rebuild_interval)) == 0;
                if (tree_due) {
                    if (!gpu_engine.build_tree(mass_springs, cfg)) {
                        warnln("GPU LBVH build failed; falling back to CPU: {}",
                               gpu_engine.error_message());
                        gpu_ready = false;
                        gpu::set_active(false);
                        simulation_settings settings = get_settings();
                        settings.gpu_physics = false;
                        set_settings(settings);
                        octree::build_octree_morton(mass_springs.tree, mass_springs.positions,
                                                    thread_pool, cfg);
                    } else {
                        gpu_tree_rebuilt = true;
                    }
                    last_mass_count = position_count;
                    tree_ms = gpu_engine.gpu_tree_build_ms();
                    tree_cpu_ms = 0.0f;
                    wait_ms = 0.0f;
                }
            } else if (mass_springs.tree.empty() || !cfg.async_octree || size_changed) {
                const auto sync_start = std::chrono::high_resolution_clock::now();
                octree::build_octree_morton(mass_springs.tree, mass_springs.positions, thread_pool,
                                            cfg);
                last_mass_count = position_count;
                tree_ms = static_cast<float>(elapsed_ms(sync_start));
                tree_cpu_ms = tree_ms;
            } else if (step_index % static_cast<size_t>(std::max(1, cfg.rebuild_interval)) == 0) {
                std::vector<Vector3> positions = mass_springs.positions;

                octree_future = octree_thread.submit_task(
                    [&tree_buffer, &tree_ms, &tree_cpu_ms, cfg,
                     positions = std::move(positions)]()
                    {
                        const auto tree_start = std::chrono::high_resolution_clock::now();
#if !defined(_WIN32)
                        timespec cpu_start{};
                        timespec cpu_end{};
                        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_start);
#endif

                        octree::build_octree_morton(tree_buffer, positions, std::nullopt, cfg);

#if !defined(_WIN32)
                        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_end);
#endif
                        tree_ms = static_cast<float>(
                            std::chrono::duration<double, std::milli>(
                                std::chrono::high_resolution_clock::now() - tree_start)
                                .count());
#if defined(_WIN32)
                        tree_cpu_ms = tree_ms;
#else
                        tree_cpu_ms =
                            static_cast<float>(cpu_end.tv_sec - cpu_start.tv_sec) * 1000.0f +
                            static_cast<float>(cpu_end.tv_nsec - cpu_start.tv_nsec) / 1.0e6f;
#endif
                    });
            }

            const bool active_gpu = gpu_ready && cfg.gpu_physics;
            const float build_sample = active_gpu
                ? (gpu_tree_rebuilt ? gpu_engine.gpu_tree_build_ms() : 0.0f)
                : static_cast<float>(elapsed_ms(stage_start));
            build_ms = 0.9f * build_ms + 0.1f * build_sample;
            stage_start = std::chrono::high_resolution_clock::now();

            bool step_processed = false;
            const bool tree_ready = active_gpu
                ? gpu_engine.gpu_tree_matches(mass_springs.positions.size())
                : (!mass_springs.tree.empty() &&
                   mass_springs.tree.positions_snapshot().size() == mass_springs.positions.size());
            using_gpu_tree = active_gpu && tree_ready;

            if (active_gpu) {
                if (tree_ready) {
                    unsigned int busy_a = 0;
                    unsigned int busy_b = 0;
                    {
#ifdef TRACY
                        std::lock_guard<LockableBase(std::mutex)> lock(state.data_mtx);
#else
                        std::lock_guard<std::mutex> lock(state.data_mtx);
#endif
                        busy_a = state.gpu_vbo_id;
                        busy_b = state.renderer_vbo_id;
                    }

                    const bool solve_constraints =
                        step_index % static_cast<size_t>(std::max(1, cfg.constraint_interval)) == 0;
                    const bool gpu_step_ok =
                        gpu_engine.step(mass_springs, cfg, timestep * cfg.sim_speed,
                                        solve_constraints, current_idx, need_cpu_positions, busy_a,
                                        busy_b, gpu_pub);
                    if (gpu_step_ok) {
                        const float measured_gpu = gpu_engine.last_gpu_step_ms();
                        gpu_step_ms = 0.9f * gpu_step_ms + 0.1f * measured_gpu;
                        repulsion_ms = gpu_step_ms;
                        spring_ms = 0.0f;
                        integrate_ms = 0.0f;
                        tree_ms = gpu_engine.gpu_tree_build_ms();
                        step_processed = true;
                    } else {
                        warnln("GPU physics failed; falling back to CPU: {}",
                               gpu_engine.error_message());
                        gpu_ready = false;
                        gpu::set_active(false);
                        simulation_settings settings = get_settings();
                        settings.gpu_physics = false;
                        set_settings(settings);
                    }
                }
            } else {
                mass_springs.calculate_spring_forces(thread_pool);
                mass_springs.calculate_repulsion_forces(thread_pool);
                repulsion_ms =
                    0.9f * repulsion_ms + 0.1f * static_cast<float>(elapsed_ms(stage_start));
                stage_start = std::chrono::high_resolution_clock::now();

                mass_springs.update(timestep * cfg.sim_speed, thread_pool);
                integrate_ms =
                    0.9f * integrate_ms + 0.1f * static_cast<float>(elapsed_ms(stage_start));
                stage_start = std::chrono::high_resolution_clock::now();

                if (step_index % static_cast<size_t>(std::max(1, cfg.constraint_interval)) == 0) {
                    mass_springs.solve_distance_constraints(std::max(1, cfg.constraint_iterations),
                                                            thread_pool);
                }
                spring_ms = 0.9f * spring_ms + 0.1f * static_cast<float>(elapsed_ms(stage_start));
                gpu_step_ms = 0.0f;
                step_processed = true;
            }

            stepped = step_processed;
            if (step_processed) {
                ++loop_iterations;
                physics_accumulator -= std::chrono::duration<double>(timestep);
            }
        }

        if (octree_future.valid()) {
            const auto wait_start = std::chrono::high_resolution_clock::now();
            octree_future.wait();
            octree_future = std::future<void>{};
            std::swap(mass_springs.tree, tree_buffer);
            wait_ms = 0.9f * wait_ms + 0.1f * static_cast<float>(elapsed_ms(wait_start));
        }

        if (stepped) {
            const float step_sample = gpu_selected
                ? (gpu_engine.last_gpu_step_ms() +
                   (gpu_tree_rebuilt ? gpu_engine.gpu_tree_build_ms() : 0.0f))
                : static_cast<float>(elapsed_ms(step_start));
            state.step_ms = 0.9f * state.step_ms + 0.1f * step_sample;
        }

        const bool ups_rollover = ups_accumulator.count() >= 1.0;
        if (stepped || state_mutated || ups_rollover) {
#ifdef TRACY
            FrameMarkStart("PhysicsThreadProduceLock");
#endif
            {
#ifdef TRACY
                std::lock_guard<LockableBase(std::mutex)> lock(state.data_mtx);
#else
                std::lock_guard<std::mutex> lock(state.data_mtx);
#endif
                if (ups_rollover) {
                    state.ups = loop_iterations;
                    loop_iterations = 0;
                    ups_accumulator = std::chrono::duration<double>(0);
                }
                if (using_gpu_tree && gpu_engine.gpu_tree_ready()) {
                    state.mass_center = gpu_engine.gpu_tree_center();
                } else if (mass_springs.tree.empty()) {
                    state.mass_center = Vector3Zero();
                } else {
                    state.mass_center = mass_springs.tree.root().mass_center;
                }

                if (gpu_selected && gpu_pub.vbo_id != 0) {
                    if (state.gpu_vbo_fence != nullptr) {
                        gpu_physics::delete_sync(state.gpu_vbo_fence);
                    }
                    state.gpu_vbo_id = gpu_pub.vbo_id;
                    state.gpu_vbo_count = gpu_pub.count;
                    state.gpu_vbo_fence = gpu_pub.fence;
                    state.gpu_vbo_ready = true;
                    if (gpu_engine.has_current_mass_position()) {
                        state.current_mass_pos = gpu_engine.current_mass_position();
                        state.has_current_mass_pos = true;
                    } else if (current_idx < mass_springs.positions.size()) {
                        state.current_mass_pos = mass_springs.positions[current_idx];
                        state.has_current_mass_pos = true;
                    }

                    // Only copy CPU positions when explicitly requested (picking / solution lines).
                    if (need_cpu_positions) {
                        state.masses.assign(mass_springs.positions.begin(),
                                            mass_springs.positions.end());
                        state.data_ready = true;
                    }
                } else if (!gpu_selected && (stepped || state_mutated)) {
                    clear_gpu_vbo_locked();
                    state.masses.assign(mass_springs.positions.begin(),
                                        mass_springs.positions.end());
                    if (current_idx < mass_springs.positions.size()) {
                        state.current_mass_pos = mass_springs.positions[current_idx];
                        state.has_current_mass_pos = true;
                    }
                    state.data_ready = true;
                }

                state.mass_count = mass_springs.positions.size();
                state.spring_count = mass_springs.springs.size();
                state.build_ms = build_ms;
                state.tree_ms = tree_ms;
                state.tree_cpu_ms = tree_cpu_ms;
                state.wait_ms = wait_ms;
                if (using_gpu_tree && gpu_engine.gpu_tree_ready()) {
                    state.tree_nodes = gpu_engine.gpu_tree_nodes();
                    state.tree_children = gpu_engine.gpu_tree_children();
                    state.tree_stages = gpu_engine.gpu_tree_stages();
                } else {
                    state.tree_nodes = mass_springs.tree.node_count();
                    state.tree_children = mass_springs.tree.child_count();
                    state.tree_stages = mass_springs.tree.stage_ms;
                }
                state.spring_ms = spring_ms;
                state.repulsion_ms = repulsion_ms;
                state.gpu_step_ms = gpu_step_ms;
                state.integrate_ms = integrate_ms;

                publish_tracked_memory();
                state.readback_bytes.store(state.masses.capacity() * sizeof(Vector3),
                                           std::memory_order_relaxed);
            }
#ifdef TRACY
            FrameMarkEnd("PhysicsThreadProduceLock");
#endif
        }

        if (!stepped) {
            const double remaining_s = timestep - physics_accumulator.count();
            if (remaining_s > 0.0002) {
                const auto sleep_us = std::min<long long>(
                    1000, static_cast<long long>((remaining_s - 0.0001) * 1.0e6));
                if (sleep_us > 0) {
                    std::this_thread::sleep_for(std::chrono::microseconds(sleep_us));
                }
            }
        }

#ifdef TRACY
        FrameMarkEnd("PhysicsThread");
#endif
    }

    {
#ifdef TRACY
        std::lock_guard<LockableBase(std::mutex)> lock(state.data_mtx);
#else
        std::lock_guard<std::mutex> lock(state.data_mtx);
#endif
        clear_gpu_vbo_locked();
    }

    gpu_engine.shutdown();
    if (gpu != nullptr) {
        gpu->release_current();
    }
    gpu::set_active(false);
}

auto cpu_layout_engine::clear_cmd() -> void
{
#ifdef TRACY
    std::lock_guard<LockableBase(std::mutex)> lock(state.command_mtx);
#else
    std::lock_guard<std::mutex> lock(state.command_mtx);
#endif
    state.pending_commands.emplace(clear_graph{});
}

auto cpu_layout_engine::add_mass_cmd() -> void
{
#ifdef TRACY
    std::lock_guard<LockableBase(std::mutex)> lock(state.command_mtx);
#else
    std::lock_guard<std::mutex> lock(state.command_mtx);
#endif
    state.pending_commands.emplace(add_mass{});
}

auto cpu_layout_engine::add_spring_cmd(const size_t a, const size_t b) -> void
{
#ifdef TRACY
    std::lock_guard<LockableBase(std::mutex)> lock(state.command_mtx);
#else
    std::lock_guard<std::mutex> lock(state.command_mtx);
#endif
    state.pending_commands.emplace(add_spring{a, b});
}

auto cpu_layout_engine::add_mass_springs_cmd(const size_t num_masses,
                                             const std::vector<spring>& springs) -> void
{
#ifdef TRACY
    std::lock_guard<LockableBase(std::mutex)> lock(state.command_mtx);
#else
    std::lock_guard<std::mutex> lock(state.command_mtx);
#endif
    state.pending_commands.emplace(bulk_add{num_masses, springs});
}
