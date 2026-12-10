#include "puzzle_space.hpp"

#include "config.hpp"
#include "placement_space.hpp"
#include "util.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <format>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <numeric>
#include <ranges>
#include <thread>
#include <vector>

namespace
{
constexpr u32 INVALID_INDEX = std::numeric_limits<u32>::max();
constexpr size_t BATCH_STATE_BUDGET = 64'000'000;

/**
 * Neighbour lookup. Debug builds verify membership with the checked find();
 * release builds use the unchecked MPHF lookup because the placement set is
 * closed under moves, so every generated neighbour is a member.
 */
inline auto neighbour_id(const placement_table& table, const u8* key, bool& missing) -> u32
{
#ifdef NDEBUG
    (void)missing;
    return table.lookup(key);
#else
    const std::optional<u32> found = table.find(key);
    if (!found) {
        missing = true;
        return INVALID_INDEX;
    }
    return *found;
#endif
}

auto movable_block_count(const puzzle& board) -> size_t
{
    return board.block_count();
}

// (phase names are no longer used by the runner; progress exposes the enum directly)

auto run_parallel(threadpool pool, const size_t count, const std::function<void(size_t)>& work)
    -> void
{
    if (count == 0) {
        return;
    }
    if (pool && *pool) {
        // Dynamic work distribution: the partition sizes differ by orders of
        // magnitude, so contiguous blocks would leave most workers idle.
        const size_t workers = std::min(count, static_cast<size_t>((*pool)->get_thread_count()));
        std::atomic<size_t> next{0};
        (*pool)
            ->submit_loop(
                0, workers,
                [&](size_t)
                {
                    while (true) {
                        const size_t index = next.fetch_add(1, std::memory_order_relaxed);
                        if (index >= count) {
                            break;
                        }
                        work(index);
                    }
                },
                0)
            .wait();
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        work(i);
    }
}

struct phase_times
{
    std::atomic<std::int64_t> enumerate{0};
    std::atomic<std::int64_t> index{0};
    std::atomic<std::int64_t> components{0};
    std::atomic<std::int64_t> bfs{0};
    std::atomic<std::int64_t> aggregate{0};
    std::atomic<std::int64_t> repr{0};
};

struct explore_shared
{
    const placement_space& space;
    const puzzle_space_config& config;
    std::stop_token stop;
    std::mutex& result_mtx;
    std::vector<puzzle_space_cluster>& clusters;
    std::atomic<size_t>& done;
    std::atomic<size_t>& winnable;
    std::atomic<size_t>& unwinnable;
    std::atomic<bool>& cancelled;
    puzzle_space_progress& progress;
    std::atomic<size_t>& work;       // in thirds of a placement
    std::atomic<size_t>& enumerated; // states enumerated or skipped
    std::chrono::steady_clock::time_point explore_start;
    phase_times& times;
    size_t bytes_per_state = 0;
};

auto store_max(std::atomic<size_t>& target, const size_t value) -> void
{
    size_t current = target.load(std::memory_order_relaxed);
    while (current < value &&
           !target.compare_exchange_weak(current, value, std::memory_order_relaxed)) {
    }
}

/**
 * Counts partitions that are in flight. The exploration phase runs a batch of
 * small partitions next to at most one giant one, so the UI can report both the
 * aggregated index progress and how many partitions are being worked on.
 */
class active_partition_scope
{
public:
    explicit active_partition_scope(std::atomic<size_t>& counter) : counter_(counter)
    {
        counter_.fetch_add(1, std::memory_order_relaxed);
    }

    ~active_partition_scope()
    {
        counter_.fetch_sub(1, std::memory_order_relaxed);
    }

    active_partition_scope(const active_partition_scope&) = delete;
    auto operator=(const active_partition_scope&) -> active_partition_scope& = delete;

private:
    std::atomic<size_t>& counter_;
};

auto clock_now() -> std::chrono::steady_clock::time_point
{
    return std::chrono::steady_clock::now();
}

auto add_time(std::atomic<std::int64_t>& target, const std::chrono::steady_clock::time_point start)
    -> void
{
    target.fetch_add(
        std::chrono::duration_cast<std::chrono::nanoseconds>(clock_now() - start).count(),
        std::memory_order_relaxed);
}

// Cancellation helper for the long single-threaded passes: records the stop and
// lets the caller bail out.
inline auto stop_requested(explore_shared& shared) -> bool
{
    if (shared.stop.stop_requested()) {
        shared.cancelled.store(true, std::memory_order_relaxed);
        return true;
    }
    return false;
}

// A step reports its completion as permille of its total.
inline auto stage_permille(const size_t done, const size_t total) -> size_t
{
    return total == 0 ? 0 : std::min<size_t>(1000, done * 1000 / total);
}

/**
 * Claims a worker's progress slot for one long step. The slot stores the step and
 * its permille progress and is cleared when the scope ends, so the snapshot can
 * aggregate the progress of all workers that are currently in a step.
 */
class stage_scope
{
public:
    stage_scope(puzzle_space_progress& progress, const size_t worker,
                const puzzle_space_stage stage, const size_t states)
        : slot_(progress.stage_slots[worker % PUZZLE_SPACE_STAGE_WORKERS]),
          states_(progress.stage_slot_states[worker % PUZZLE_SPACE_STAGE_WORKERS])
    {
        // Write the weight first so a reader that sees the slot always sees the
        // matching state count.
        states_.store(states, std::memory_order_relaxed);
        slot_.store(pack_stage_slot(stage, 0), std::memory_order_relaxed);
    }

    ~stage_scope()
    {
        slot_.store(0, std::memory_order_relaxed);
        states_.store(0, std::memory_order_relaxed);
    }

    stage_scope(const stage_scope&) = delete;
    auto operator=(const stage_scope&) -> stage_scope& = delete;

private:
    std::atomic<u64>& slot_;
    std::atomic<size_t>& states_;
};

// Publishes the progress of the current long step. A slot only ever moves
// forward, so overlapping reports cannot make the aggregate jump backwards.
auto publish_stage(puzzle_space_progress& progress, const size_t worker,
                   const puzzle_space_stage stage, const size_t permille) -> void
{
    std::atomic<u64>& slot = progress.stage_slots[worker % PUZZLE_SPACE_STAGE_WORKERS];
    const u64 value = pack_stage_slot(stage, permille);
    u64 current = slot.load(std::memory_order_relaxed);
    while (current < value &&
           !slot.compare_exchange_weak(current, value, std::memory_order_relaxed)) {
    }
}

struct index_progress_context
{
    puzzle_space_progress* progress = nullptr;
    size_t worker = 0;
};

auto report_index_progress(void* raw, const size_t done, const size_t total) -> void
{
    auto* context = static_cast<index_progress_context*>(raw);
    publish_stage(*context->progress, context->worker, puzzle_space_stage::indexing,
                  stage_permille(done, total));
}

/**
 * Publishes the smooth progress counters. Each placement contributes two
 * work units: enumeration and exploration/aggregation. The displayed
 * placement count and the progress bar therefore advance inside a partition,
 * not only when it finishes.
 */
auto publish_progress(explore_shared& shared) -> void
{
    const size_t done = shared.work.load(std::memory_order_relaxed) / 2;
    store_max(shared.progress.candidates_done, done);
    store_max(shared.progress.states_explored, shared.enumerated.load(std::memory_order_relaxed));

    const size_t total = shared.progress.candidates_total.load(std::memory_order_relaxed);
    if (done >= total) {
        shared.progress.eta_seconds.store(0, std::memory_order_relaxed);
        return;
    }

    const double elapsed =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - shared.explore_start)
            .count();
    if (elapsed > 0.5 && done > 0) {
        const double rate = static_cast<double>(done) / elapsed;
        if (rate > 0.0) {
            shared.progress.eta_seconds.store(
                static_cast<std::int64_t>((static_cast<double>(total - done) / rate) + 0.5),
                std::memory_order_relaxed);
        }
    }
}

struct emit_context
{
    placement_table* table = nullptr;
    std::vector<u32>* goals = nullptr;
    explore_shared* shared = nullptr;
    size_t pending = 0;
    bool collect_goals = false;
};

auto emit_placement(void* raw, const u8* key, const bool goal) -> void
{
    auto* context = static_cast<emit_context*>(raw);
    const u32 id = context->table->insert(key);
    if (goal && context->collect_goals) {
        context->goals->push_back(id);
    }

    ++context->pending;
    if ((context->pending & 0x3fff) == 0) {
        context->shared->work.fetch_add(context->pending, std::memory_order_relaxed);
        context->shared->enumerated.fetch_add(context->pending, std::memory_order_relaxed);
        context->pending = 0;
        publish_progress(*context->shared);
    }
}

// ---------------------------------------------------------------------------
// Intra-partition parallelism for large partitions
// ---------------------------------------------------------------------------

constexpr size_t LARGE_PARTITION_THRESHOLD = 100'000;
constexpr u64 UNVISITED_STATE = ~u64{0};

auto uf_find_atomic(std::vector<u32>& parent, u32 value) -> u32
{
    while (true) {
        const u32 current = std::atomic_ref(parent[value]).load(std::memory_order_relaxed);
        if (current == value) {
            return value;
        }
        const u32 grandparent = std::atomic_ref(parent[current]).load(std::memory_order_relaxed);
        std::atomic_ref(parent[value]).store(grandparent, std::memory_order_relaxed);
        value = grandparent;
    }
}

auto uf_unite_atomic(std::vector<u32>& parent, u32 a, u32 b) -> void
{
    while (true) {
        a = uf_find_atomic(parent, a);
        b = uf_find_atomic(parent, b);
        if (a == b) {
            return;
        }
        if (a < b) {
            u32 expected = b;
            if (std::atomic_ref(parent[b]).compare_exchange_weak(expected, a,
                                                                 std::memory_order_relaxed)) {
                return;
            }
        } else {
            u32 expected = a;
            if (std::atomic_ref(parent[a]).compare_exchange_weak(expected, b,
                                                                 std::memory_order_relaxed)) {
                return;
            }
        }
    }
}

/**
 * Goal-labeled multi-source BFS. Every visited state atomically records both its
 * shortest distance to any goal (high 32 bits) and its seed component label
 * (low 32 bits) in a single u64. Whenever an edge connects two differently
 * labeled waves, their seed labels are united in `label_parent`. Unwinnable
 * components are never touched at all.
 */
auto run_labeled_bfs(explore_shared& shared, const placement_partition& partition,
                     const placement_table& table, std::vector<u64>& state_info,
                     std::vector<u32>& label_parent, std::vector<u32> seeds, threadpool pool)
    -> size_t
{
    const bool use_parallel = pool && *pool && (*pool)->get_thread_count() >= 2;
    const size_t max_workers = use_parallel ? (*pool)->get_thread_count() : 1;

    std::vector<u32> frontier = std::move(seeds);
    std::vector<std::vector<u32>> next_buffers(max_workers);
    std::atomic<size_t> missing{0};

    shared.work.fetch_add(frontier.size(), std::memory_order_relaxed);
    publish_progress(shared);

    u32 level = 0;
    while (!frontier.empty()) {
        if (stop_requested(shared)) {
            return missing.load(std::memory_order_relaxed);
        }

        const u32 next_distance = level + 1;
        const u64 dist_bits = static_cast<u64>(next_distance) << 32;

        if (use_parallel && frontier.size() >= 64) {
            const size_t workers = std::min(max_workers, frontier.size());
            for (size_t w = 0; w < workers; ++w) {
                next_buffers[w].clear();
            }

            run_parallel(
                pool, workers,
                [&](const size_t worker)
                {
                    const size_t start = worker * frontier.size() / workers;
                    const size_t end = (worker + 1) * frontier.size() / workers;
                    std::vector<u32>& output = next_buffers[worker];
                    size_t local_missing = 0;

                    for (size_t i = start; i < end; ++i) {
                        if (((i - start) & 0x3fff) == 0 && shared.stop.stop_requested()) {
                            break;
                        }
                        const u32 state = frontier[i];
                        const u32 my_label =
                            uf_find_atomic(label_parent, static_cast<u32>(state_info[state]));
                        const u64 desired = dist_bits | static_cast<u64>(my_label);

                        shared.space.for_each_move(
                            partition, table.key(state),
                            [&](const u8* moved_key)
                            {
                                bool is_missing = false;
                                const u32 next = neighbour_id(table, moved_key, is_missing);
                                if (next == INVALID_INDEX) {
                                    ++local_missing;
                                    return;
                                }
                                std::atomic_ref<u64> slot(state_info[next]);
                                u64 existing = slot.load(std::memory_order_relaxed);
                                if (existing == UNVISITED_STATE) {
                                    if (slot.compare_exchange_strong(existing, desired,
                                                                     std::memory_order_relaxed)) {
                                        output.push_back(next);
                                        return;
                                    }
                                }
                                const u32 other_label = static_cast<u32>(existing);
                                if (other_label != my_label) {
                                    uf_unite_atomic(label_parent, my_label, other_label);
                                }
                            });
                    }
                    if (local_missing != 0) {
                        missing.fetch_add(local_missing, std::memory_order_relaxed);
                    }
                });

            if (stop_requested(shared)) {
                return missing.load(std::memory_order_relaxed);
            }

            size_t total_next = 0;
            for (size_t w = 0; w < workers; ++w) {
                total_next += next_buffers[w].size();
            }
            frontier.clear();
            frontier.reserve(total_next);
            for (size_t w = 0; w < workers; ++w) {
                frontier.insert(frontier.end(), next_buffers[w].begin(), next_buffers[w].end());
            }
        } else {
            std::vector<u32>& output = next_buffers[0];
            output.clear();
            size_t local_missing = 0;
            for (size_t i = 0; i < frontier.size(); ++i) {
                if ((i & 0x3fff) == 0 && stop_requested(shared)) {
                    return missing.load(std::memory_order_relaxed);
                }
                const u32 state = frontier[i];
                u32 my_label = static_cast<u32>(state_info[state]);
                while (label_parent[my_label] != my_label) {
                    label_parent[my_label] = label_parent[label_parent[my_label]];
                    my_label = label_parent[my_label];
                }
                const u64 desired = dist_bits | static_cast<u64>(my_label);

                shared.space.for_each_move(
                    partition, table.key(state),
                    [&](const u8* moved_key)
                    {
                        bool is_missing = false;
                        const u32 next = neighbour_id(table, moved_key, is_missing);
                        if (next == INVALID_INDEX) {
                            ++local_missing;
                            return;
                        }
                        const u64 existing = state_info[next];
                        if (existing == UNVISITED_STATE) {
                            state_info[next] = desired;
                            output.push_back(next);
                            return;
                        }
                        u32 other = static_cast<u32>(existing);
                        if (other != my_label) {
                            u32 a = my_label;
                            while (label_parent[a] != a) {
                                label_parent[a] = label_parent[label_parent[a]];
                                a = label_parent[a];
                            }
                            while (label_parent[other] != other) {
                                label_parent[other] = label_parent[label_parent[other]];
                                other = label_parent[other];
                            }
                            if (a != other) {
                                if (a < other) {
                                    label_parent[other] = a;
                                } else {
                                    label_parent[a] = other;
                                }
                            }
                        }
                    });
            }
            if (local_missing != 0) {
                missing.fetch_add(local_missing, std::memory_order_relaxed);
            }
            frontier.swap(output);
        }

        shared.work.fetch_add(frontier.size(), std::memory_order_relaxed);
        publish_progress(shared);
        ++level;
    }

    return missing.load(std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// Two-bit component/distance sweep used by batch-mode partitions
// ---------------------------------------------------------------------------

inline auto bit_test(const std::vector<u64>& bits, const size_t index) -> bool
{
    return ((bits[index >> 6] >> (index & 63)) & 1u) != 0;
}

inline auto bit_set(std::vector<u64>& bits, const size_t index) -> void
{
    bits[index >> 6] |= u64(1) << (index & 63);
}

struct sweep_state
{
    u32 id = 0;
    std::array<u8, 12> key{};
};

struct sweep_context
{
    explore_shared& shared;
    const placement_partition& partition;
    const placement_table& table;
    std::vector<u64>& component_seen;
    std::vector<u64>& distance_seen;
    std::vector<puzzle_space_cluster>& local;
    size_t& visited;
    size_t bytes = 0;
    size_t pending_work = 0;
    bool cancelled = false;
    // Reused across the components of this partition to avoid per-component allocations.
    // Carrying keys inline keeps frontier reads sequential in L1 instead of chasing table.key().
    std::vector<sweep_state> frontier;
    std::vector<sweep_state> next;
    std::vector<sweep_state> component_goals;
    std::vector<u32> component_states;
};

auto explore_component(sweep_context& context, const sweep_state& seed) -> void
{
    explore_shared& shared = context.shared;
    const placement_partition& partition = context.partition;
    const placement_table& table = context.table;
    const size_t bytes = context.bytes;

    std::vector<sweep_state>& frontier = context.frontier;
    std::vector<sweep_state>& next = context.next;
    std::vector<sweep_state>& component_goals = context.component_goals;
    std::vector<u32>& component_states = context.component_states;
    frontier.clear();
    next.clear();
    component_goals.clear();
    component_states.clear();
    frontier.push_back(seed);
    bit_set(context.component_seen, seed.id);

    // Pass 1: discover the component and collect its members and goal states.
    // Canonical state_repr() is deferred until the component clears min_moves.
    std::int32_t level = 0;
    while (!frontier.empty()) {
        next.clear();
        for (size_t i = 0; i < frontier.size(); ++i) {
            if ((i & 0x3fff) == 0 && shared.stop.stop_requested()) {
                context.cancelled = true;
                return;
            }
            const sweep_state& entry = frontier[i];
            component_states.push_back(entry.id);
            if (shared.space.is_goal(entry.key.data())) {
                component_goals.push_back(entry);
            }
            shared.space.for_each_move(partition, entry.key.data(),
                                       [&](const u8* moved_key)
                                       {
                                           const u32 nb = table.lookup(moved_key);
                                           if (!bit_test(context.component_seen, nb)) {
                                               bit_set(context.component_seen, nb);
                                               sweep_state child;
                                               child.id = nb;
                                               std::memcpy(child.key.data(), moved_key, bytes);
                                               next.push_back(child);
                                           }
                                       });
        }
        context.pending_work += frontier.size();
        if (context.pending_work >= 0x4000) {
            shared.work.fetch_add(context.pending_work, std::memory_order_relaxed);
            context.pending_work = 0;
            publish_progress(shared);
        }
        if (next.empty()) {
            break;
        }
        frontier.swap(next);
        ++level;
    }

    const size_t component_size = component_states.size();
    context.visited += component_size;

    // No state can be farther from the goal set than from the seed, so a component
    // that is too flat for this walk cannot produce a cluster.
    if (level < shared.config.min_moves) {
        return;
    }

    std::int32_t max_distance = level;
    if (component_goals.size() > 1) {
        // Pass 2: multi-source level BFS from the goals of this component. It also
        // stops with the last level still in `frontier`.
        for (const sweep_state& goal : component_goals) {
            bit_set(context.distance_seen, goal.id);
        }
        frontier = component_goals;
        next.clear();
        max_distance = 0;
        while (!frontier.empty()) {
            next.clear();
            for (size_t i = 0; i < frontier.size(); ++i) {
                if ((i & 0x3fff) == 0 && shared.stop.stop_requested()) {
                    context.cancelled = true;
                    return;
                }
                const sweep_state& entry = frontier[i];
                shared.space.for_each_move(partition, entry.key.data(),
                                           [&](const u8* moved_key)
                                           {
                                               const u32 nb = table.lookup(moved_key);
                                               if (!bit_test(context.distance_seen, nb)) {
                                                   bit_set(context.distance_seen, nb);
                                                   sweep_state child;
                                                   child.id = nb;
                                                   std::memcpy(child.key.data(), moved_key, bytes);
                                                   next.push_back(child);
                                               }
                                           });
            }
            if (next.empty()) {
                break;
            }
            frontier.swap(next);
            ++max_distance;
        }
    }

    if (max_distance < shared.config.min_moves || frontier.empty()) {
        return;
    }

    // Only qualifying components pay for canonical state_repr() ordering.
    u32 min_id = component_states[0];
    std::array<u64, 4> min_repr = shared.space.state_repr(partition, table.key(min_id));
    for (size_t i = 1; i < component_states.size(); ++i) {
        const u32 id = component_states[i];
        const std::array<u64, 4> repr = shared.space.state_repr(partition, table.key(id));
        if (placement_repr_less(repr, min_repr)) {
            min_id = id;
            min_repr = repr;
        }
    }

    const sweep_state* hardest = &frontier[0];
    std::array<u64, 4> hardest_repr =
        shared.space.state_repr(partition, hardest->key.data());
    for (size_t i = 1; i < frontier.size(); ++i) {
        const std::array<u64, 4> repr = shared.space.state_repr(partition, frontier[i].key.data());
        if (placement_repr_less(repr, hardest_repr)) {
            hardest = &frontier[i];
            hardest_repr = repr;
        }
    }

    context.local.push_back(puzzle_space_cluster{
        shared.space.to_puzzle(partition, table.key(min_id)),
        shared.space.to_puzzle(partition, hardest->key.data()),
        max_distance,
        component_size,
        partition.blocks,
        partition.wall_pieces,
    });
}

/**
 * Serial component-by-component sweep for batch-mode partitions. Every
 * unvisited goal starts a component walk carrying inline keys in the frontier.
 */
auto sweep_components(explore_shared& shared, const placement_partition& partition,
                      const placement_table& table, const std::vector<u32>& goals,
                      const size_t state_count, std::vector<puzzle_space_cluster>& local,
                      bool& cancelled) -> size_t
{
    const size_t bit_words = (state_count + 63) / 64;
    std::vector<u64> component_seen(bit_words, 0);
    std::vector<u64> distance_seen(bit_words, 0);
    size_t visited = 0;

    sweep_context context{
        shared, partition, table, component_seen, distance_seen, local, visited,
        shared.space.key_bytes(partition.blocks), 0, false, {}, {}, {}, {},
    };

    for (const u32 goal : goals) {
        if (context.cancelled) {
            break;
        }
        if (bit_test(context.component_seen, goal)) {
            continue;
        }
        sweep_state seed;
        seed.id = goal;
        std::memcpy(seed.key.data(), table.key(goal), context.bytes);
        explore_component(context, seed);
    }
    if (context.cancelled || shared.stop.stop_requested()) {
        shared.cancelled.store(true, std::memory_order_relaxed);
        cancelled = true;
        return visited;
    }

    // Flush any remaining work + unwinnable states (never visited by goal-seeded sweep).
    shared.work.fetch_add(context.pending_work + (state_count - visited),
                          std::memory_order_relaxed);
    publish_progress(shared);
    return visited;
}

auto finish_partition(explore_shared& shared, std::vector<puzzle_space_cluster>& local,
                      const size_t visited, const size_t state_count) -> void
{
    {
        std::lock_guard<std::mutex> lock(shared.result_mtx);
        shared.clusters.insert(shared.clusters.end(), local.begin(), local.end());
        shared.progress.clusters_found.store(shared.clusters.size(), std::memory_order_relaxed);
        shared.progress.result_bytes.store(
            shared.clusters.size() * (sizeof(puzzle_space_cluster) + 2 * sizeof(puzzle) + 32),
            std::memory_order_relaxed);
    }

    shared.done.fetch_add(state_count, std::memory_order_relaxed);
    shared.winnable.fetch_add(visited, std::memory_order_relaxed);
    shared.unwinnable.fetch_add(state_count - visited, std::memory_order_relaxed);
    shared.progress.unique_candidates.store(shared.winnable.load(std::memory_order_relaxed),
                                            std::memory_order_relaxed);
    shared.progress.duplicate_candidates.store(shared.unwinnable.load(std::memory_order_relaxed),
                                               std::memory_order_relaxed);
    publish_progress(shared);
}

class live_memory_guard
{
public:
    live_memory_guard(explore_shared& shared, const size_t states)
        : shared_(shared), states_(states), bytes_(states * shared.bytes_per_state)
    {
        shared_.progress.live_states.fetch_add(states_, std::memory_order_relaxed);
        const size_t live_bytes =
            shared_.progress.cache_bytes.fetch_add(bytes_, std::memory_order_relaxed) + bytes_;
        store_max(shared_.progress.projected_peak_bytes, live_bytes * 11 / 10);
    }

    ~live_memory_guard()
    {
        shared_.progress.live_states.fetch_sub(states_, std::memory_order_relaxed);
        shared_.progress.cache_bytes.fetch_sub(bytes_, std::memory_order_relaxed);
    }

    live_memory_guard(const live_memory_guard&) = delete;
    auto operator=(const live_memory_guard&) -> live_memory_guard& = delete;

private:
    explore_shared& shared_;
    size_t states_ = 0;
    size_t bytes_ = 0;
};

struct built_partition
{
    built_partition(const size_t expected, const size_t key_bytes) : table(expected, key_bytes)
    {}

    placement_table table;
    std::vector<u32> goals;
    size_t state_count = 0;
    bool parallel = false;
    // Keeps the partition's memory accounted for until it has been explored.
    std::unique_ptr<live_memory_guard> live;
};

/**
 * Enumerates one partition into a fresh placement_table (collecting goals).
 * Separated from index construction so a group of large partitions can be
 * enumerated concurrently before each one runs its whole-pool parallel index
 * build and BFS.
 */
auto enumerate_partition(explore_shared& shared, const size_t index, const bool allow_parallel)
    -> std::unique_ptr<built_partition>
{
    if (stop_requested(shared)) {
        return nullptr;
    }

    const placement_partition& partition = shared.space.partition(index);
    if (partition.placements == 0) {
        return nullptr;
    }

    // Parts that can be discarded without exploring them: no placement reaches the
    // goal, a component can never be harder than placements - 1 moves, or the
    // partition fills the board completely so no legal move exists at all.
    const bool too_small = partition.placements <= static_cast<size_t>(shared.config.min_moves);
    const bool board_full =
        shared.config.min_moves >= 1 && partition.area >= shared.space.free_cells(partition);
    if (!partition.has_goal || too_small || board_full) {
        shared.work.fetch_add(partition.placements * 2, std::memory_order_relaxed);
        shared.enumerated.fetch_add(partition.placements, std::memory_order_relaxed);
        publish_progress(shared);

        shared.done.fetch_add(partition.placements, std::memory_order_relaxed);
        shared.unwinnable.fetch_add(partition.placements, std::memory_order_relaxed);
        shared.progress.duplicate_candidates.store(
            shared.unwinnable.load(std::memory_order_relaxed), std::memory_order_relaxed);
        return nullptr;
    }

    const bool use_parallel = allow_parallel && partition.placements >= LARGE_PARTITION_THRESHOLD;
    const size_t key_bytes = shared.space.key_bytes(partition.blocks);
    auto built = std::make_unique<built_partition>(partition.placements, key_bytes);
    built->parallel = use_parallel;
    built->live = std::make_unique<live_memory_guard>(shared, partition.placements);
    built->goals.reserve(std::max<size_t>(16, partition.placements / 4));

    const auto enumerate_start = clock_now();
    emit_context emit{&built->table, &built->goals, &shared, 0, true};
    bool cancelled = false;
    built->state_count =
        shared.space.enumerate(index, shared.stop, emit_placement, &emit, cancelled);
    if (cancelled) {
        shared.cancelled.store(true, std::memory_order_relaxed);
        return nullptr;
    }
    if (emit.pending != 0) {
        shared.work.fetch_add(emit.pending, std::memory_order_relaxed);
        shared.enumerated.fetch_add(emit.pending, std::memory_order_relaxed);
        emit.pending = 0;
        publish_progress(shared);
    }
    add_time(shared.times.enumerate, enumerate_start);
    if (built->state_count != partition.placements) {
        warnln("Puzzle-space partition {} enumerated {} states, counted {}", partition.blocks,
               built->state_count, partition.placements);
    }
    if (built->state_count == 0) {
        return nullptr;
    }
    return built;
}

auto index_partition(explore_shared& shared, const size_t index, built_partition& built,
                     const size_t worker, const threadpool pool) -> bool
{
    const placement_partition& partition = shared.space.partition(index);
    if (built.parallel) {
        shared.progress.stage_partition_states.store(built.state_count, std::memory_order_relaxed);
    }
    const auto index_start = clock_now();
    bool index_built = false;
    {
        const stage_scope indexing(shared.progress, worker, puzzle_space_stage::indexing,
                                   built.state_count);
        index_progress_context index_progress{&shared.progress, worker};
        index_built = built.table.build_index(&built.goals, shared.stop, report_index_progress,
                                              &index_progress, pool);
    }
    add_time(shared.times.index, index_start);
    if (!index_built) {
        if (!stop_requested(shared)) {
            warnln("Puzzle-space partition {} could not build its perfect hash index",
                   partition.blocks);
        }
        return false;
    }
    return true;
}

/**
 * Explores a partition whose index was built by build_partition(). Large
 * partitions use the pool for union/BFS, batch partitions sweep serially.
 */
auto explore_partition(explore_shared& shared, const size_t index, built_partition& built,
                       threadpool pool, const size_t worker) -> void
{
    const placement_partition& partition = shared.space.partition(index);
    const size_t state_count = built.state_count;

    if (!built.parallel) {
        // Batch-mode path: walk one component at a time from the collected goals.
        const auto sweep_start = clock_now();
        std::vector<puzzle_space_cluster> local;
        bool sweep_cancelled = false;
        const size_t visited = sweep_components(shared, partition, built.table, built.goals,
                                                state_count, local, sweep_cancelled);
        add_time(shared.times.components, sweep_start);
        if (sweep_cancelled || shared.cancelled.load(std::memory_order_relaxed)) {
            return;
        }
        finish_partition(shared, local, visited, state_count);
        return;
    }

    // 1. Goal-labeled multi-source BFS: computes shortest distance to any goal
    //    AND connected component labels in a single pass while skipping all
    //    unwinnable components.
    const auto bfs_start = clock_now();
    std::vector<u64> state_info(state_count, UNVISITED_STATE);
    std::vector<u32> seeds;
    seeds.reserve(built.goals.size());
    for (const u32 goal : built.goals) {
        if (state_info[goal] == UNVISITED_STATE) {
            const auto label = static_cast<u32>(seeds.size());
            state_info[goal] = static_cast<u64>(label);
            seeds.push_back(goal);
        }
    }
    std::vector<u32> label_parent(seeds.size());
    std::iota(label_parent.begin(), label_parent.end(), u32{0});

    const size_t missing = run_labeled_bfs(shared, partition, built.table, state_info, label_parent,
                                           std::move(seeds), pool);
    if (missing != 0) {
        warnln("Puzzle-space partition {} had {} moves outside the placement set", partition.blocks,
               missing);
    }
    if (shared.cancelled.load(std::memory_order_relaxed)) {
        return;
    }
    add_time(shared.times.bfs, bfs_start);

    // 2. Flatten goal labels into compact component ids (over goals only, not all states).
    const auto components_start = clock_now();
    std::vector<u32> label_to_comp(label_parent.size(), INVALID_INDEX);
    u32 component_count = 0;
    for (u32 i = 0; i < label_parent.size(); ++i) {
        u32 root = i;
        while (label_parent[root] != root) {
            root = label_parent[root];
        }
        label_parent[i] = root;
        if (root == i) {
            label_to_comp[i] = component_count++;
        }
    }
    for (u32 i = 0; i < label_parent.size(); ++i) {
        label_to_comp[i] = label_to_comp[label_parent[i]];
    }
    std::vector<u32>().swap(label_parent);
    add_time(shared.times.components, components_start);

    // 3. Parallel component aggregation: pass 3a collects size and max distance;
    //    pass 3b computes canonical min/hardest only for qualifying components.
    const auto aggregate_start = clock_now();
    std::vector<u32> component_size(component_count, 0);
    std::vector<int> component_max(component_count, -1);
    std::atomic<size_t> visited_total{0};
    const stage_scope aggregating(shared.progress, worker, puzzle_space_stage::aggregating,
                                  state_count);
    const size_t agg_workers =
        (pool && *pool && (*pool)->get_thread_count() >= 2) ? (*pool)->get_thread_count() : 1;

    run_parallel(
        pool, agg_workers,
        [&](const size_t w)
        {
            const size_t start = w * state_count / agg_workers;
            const size_t end = (w + 1) * state_count / agg_workers;
            size_t local_visited = 0;
            size_t local_unvisited = 0;

            for (size_t state = start; state < end; ++state) {
                if (((state - start) & 0x3fff) == 0) {
                    if (shared.stop.stop_requested()) {
                        shared.cancelled.store(true, std::memory_order_relaxed);
                        return;
                    }
                    if (w == 0) {
                        publish_stage(shared.progress, worker, puzzle_space_stage::aggregating,
                                      stage_permille(state - start, end - start) / 2);
                    }
                }
                const u64 info = state_info[state];
                if (info == UNVISITED_STATE) {
                    ++local_unvisited;
                    if ((local_unvisited & 0x3fff) == 0) {
                        shared.work.fetch_add(local_unvisited, std::memory_order_relaxed);
                        local_unvisited = 0;
                        publish_progress(shared);
                    }
                    continue;
                }
                ++local_visited;
                const u32 comp = label_to_comp[static_cast<u32>(info)];
                const int dist = static_cast<int>(info >> 32);
                std::atomic_ref(component_size[comp]).fetch_add(1, std::memory_order_relaxed);
                auto max_ref = std::atomic_ref(component_max[comp]);
                int cur = max_ref.load(std::memory_order_relaxed);
                while (cur < dist &&
                       !max_ref.compare_exchange_weak(cur, dist, std::memory_order_relaxed)) {
                }
            }
            if (local_unvisited != 0) {
                shared.work.fetch_add(local_unvisited, std::memory_order_relaxed);
                publish_progress(shared);
            }
            if (local_visited != 0) {
                visited_total.fetch_add(local_visited, std::memory_order_relaxed);
            }
        });
    if (shared.cancelled.load(std::memory_order_relaxed) || stop_requested(shared)) {
        return;
    }
    const size_t visited = visited_total.load(std::memory_order_relaxed);
    add_time(shared.times.aggregate, aggregate_start);

    // Compact qualifying components so the parallel repr pass only allocates
    // for components that actually pass min_moves.
    const auto repr_start = clock_now();
    std::vector<u32> comp_to_qual(component_count, INVALID_INDEX);
    std::vector<u32> qual_to_comp;
    for (u32 comp = 0; comp < component_count; ++comp) {
        if (component_size[comp] > 0 && component_max[comp] >= shared.config.min_moves) {
            comp_to_qual[comp] = static_cast<u32>(qual_to_comp.size());
            qual_to_comp.push_back(comp);
        }
    }

    std::vector<puzzle_space_cluster> local;
    if (!qual_to_comp.empty()) {
        const size_t qual_count = qual_to_comp.size();
        struct qual_acc
        {
            std::vector<u32> min_state;
            std::vector<std::array<u64, 4>> min_repr;
            std::vector<u32> hardest_state;
            std::vector<std::array<u64, 4>> hardest_repr;
        };
        std::vector<qual_acc> accs(agg_workers);
        for (qual_acc& acc : accs) {
            acc.min_state.assign(qual_count, INVALID_INDEX);
            acc.min_repr.resize(qual_count);
            acc.hardest_state.assign(qual_count, INVALID_INDEX);
            acc.hardest_repr.resize(qual_count);
        }

        run_parallel(
            pool, agg_workers,
            [&](const size_t w)
            {
                const size_t start = w * state_count / agg_workers;
                const size_t end = (w + 1) * state_count / agg_workers;
                qual_acc& acc = accs[w];

                for (size_t state = start; state < end; ++state) {
                    if (((state - start) & 0x3fff) == 0) {
                        if (shared.stop.stop_requested()) {
                            shared.cancelled.store(true, std::memory_order_relaxed);
                            return;
                        }
                        if (w == 0) {
                            publish_stage(shared.progress, worker, puzzle_space_stage::aggregating,
                                          500 + stage_permille(state - start, end - start) / 2);
                        }
                    }
                    const u64 info = state_info[state];
                    if (info == UNVISITED_STATE) {
                        continue;
                    }
                    const u32 comp = label_to_comp[static_cast<u32>(info)];
                    const u32 q = comp_to_qual[comp];
                    if (q == INVALID_INDEX) {
                        continue;
                    }
                    const std::array<u64, 4> repr =
                        shared.space.state_repr(partition, built.table.key(static_cast<u32>(state)));
                    if (acc.min_state[q] == INVALID_INDEX ||
                        placement_repr_less(repr, acc.min_repr[q])) {
                        acc.min_state[q] = static_cast<u32>(state);
                        acc.min_repr[q] = repr;
                    }
                    const int dist = static_cast<int>(info >> 32);
                    if (dist == component_max[comp] &&
                        (acc.hardest_state[q] == INVALID_INDEX ||
                         placement_repr_less(repr, acc.hardest_repr[q]))) {
                        acc.hardest_state[q] = static_cast<u32>(state);
                        acc.hardest_repr[q] = repr;
                    }
                }
            });
        if (shared.cancelled.load(std::memory_order_relaxed) || stop_requested(shared)) {
            return;
        }

        local.reserve(qual_count);
        for (size_t q = 0; q < qual_count; ++q) {
            u32 best_min = INVALID_INDEX;
            std::array<u64, 4> best_min_repr{};
            u32 best_hardest = INVALID_INDEX;
            std::array<u64, 4> best_hardest_repr{};
            for (size_t w = 0; w < agg_workers; ++w) {
                const qual_acc& acc = accs[w];
                if (acc.min_state[q] != INVALID_INDEX &&
                    (best_min == INVALID_INDEX ||
                     placement_repr_less(acc.min_repr[q], best_min_repr))) {
                    best_min = acc.min_state[q];
                    best_min_repr = acc.min_repr[q];
                }
                if (acc.hardest_state[q] != INVALID_INDEX &&
                    (best_hardest == INVALID_INDEX ||
                     placement_repr_less(acc.hardest_repr[q], best_hardest_repr))) {
                    best_hardest = acc.hardest_state[q];
                    best_hardest_repr = acc.hardest_repr[q];
                }
            }
            const u32 comp = qual_to_comp[q];
            local.push_back(puzzle_space_cluster{
                shared.space.to_puzzle(partition, built.table.key(best_min)),
                shared.space.to_puzzle(partition, built.table.key(best_hardest)),
                component_max[comp],
                component_size[comp],
                partition.blocks,
                partition.wall_pieces,
            });
        }
    }
    add_time(shared.times.repr, repr_start);

    finish_partition(shared, local, visited, state_count);
}

// Runs one small/medium partition end to end on a single worker.
auto process_partition_serial(explore_shared& shared, const size_t index, const size_t worker)
    -> void
{
    const active_partition_scope active(shared.progress.active_partitions);
    std::unique_ptr<built_partition> built = enumerate_partition(shared, index, false);
    if (!built) {
        return;
    }
    if (!index_partition(shared, index, *built, worker, std::nullopt)) {
        return;
    }
    explore_partition(shared, index, *built, std::nullopt, worker);
}

} // namespace

auto sort_puzzle_space_clusters(std::vector<puzzle_space_cluster>& clusters,
                                const puzzle_space_sort sort) -> void
{
    std::ranges::sort(clusters,
                      [sort](const puzzle_space_cluster& a, const puzzle_space_cluster& b)
                      {
                          if (sort == puzzle_space_sort::most_blocks_fewest_states_most_moves) {
                              if (a.block_count != b.block_count) {
                                  return a.block_count > b.block_count;
                              }
                              if (a.state_count != b.state_count) {
                                  return a.state_count < b.state_count;
                              }
                              if (a.max_moves != b.max_moves) {
                                  return a.max_moves > b.max_moves;
                              }
                              return a.cluster_id < b.cluster_id;
                          }

                          if (a.max_moves != b.max_moves) {
                              return a.max_moves > b.max_moves;
                          }
                          if (a.state_count != b.state_count) {
                              return a.state_count > b.state_count;
                          }
                          return a.cluster_id < b.cluster_id;
                      });
}

auto make_puzzle_space_config(const puzzle& board, const size_t max_blocks, const int min_moves,
                              const size_t min_blocks, const wall_search_options& wall_options)
    -> puzzle_space_config_result
{
    puzzle_space_config_result result;

    if (const auto reason = board.try_get_invalid_reason()) {
        result.error = *reason;
        return result;
    }
    if (!board.get_goal()) {
        result.error = "The board has no goal";
        return result;
    }

    const std::optional<block> target = board.try_get_target_block();
    if (!target) {
        result.error = "The board has no target block";
        return result;
    }
    if (target->get_immovable()) {
        result.error = "The target block is immovable";
        return result;
    }

    const int width = board.get_width();
    const int height = board.get_height();
    const int target_width = target->get_width();
    const int target_height = target->get_height();
    if (target_width > width || target_height > height) {
        result.error = "The target block does not fit on the board";
        return result;
    }

    if (board.get_goal_x() >= width || board.get_goal_y() >= height) {
        result.error = "The goal is outside the board";
        return result;
    }
    if (board.wall_at(static_cast<u8>(board.get_goal_x()), static_cast<u8>(board.get_goal_y()))) {
        result.error = "The goal is covered by a wall";
        return result;
    }

    blockset2 inventory;
    for (const block b : board.block_view()) {
        if (b.get_target() || b.get_immovable()) {
            continue;
        }
        inventory.insert(block(0, 0, b.get_width(), b.get_height(), false, false));
    }
    if (inventory.empty()) {
        result.error = "Add movable non-target blocks to define an inventory";
        return result;
    }

    const size_t available_blocks = movable_block_count(board);
    size_t blocks = max_blocks == 0 ? available_blocks : max_blocks;
    if (blocks < 1) {
        result.error = "At least one block is required";
        return result;
    }
    blocks = std::min(blocks, static_cast<size_t>(puzzle::MAX_BLOCKS));

    // A partition always contains the target plus at least one movable block,
    // so a minimum below 2 cannot change the result.
    size_t blocks_min = std::max<size_t>(1, min_blocks);
    if (blocks < 2) {
        // A target-only space has no partitions; keep the configuration valid
        // so it still reports an empty result instead of an error.
        blocks_min = blocks;
    } else if (blocks_min > blocks) {
        result.error = std::format("Minimum blocks ({}) cannot exceed maximum blocks ({})",
                                   blocks_min, blocks);
        return result;
    }

    const int goal_x = board.get_goal_x();
    const int goal_y = board.get_goal_y();
    u8 x0 = 0;
    u8 y0 = 0;
    u8 x1 = static_cast<u8>(width - target_width);
    u8 y1 = static_cast<u8>(height - target_height);

    if (board.get_restricted() && target_width != target_height) {
        if (target_width > target_height) {
            // Horizontal target: it can only move along its row.
            if (goal_y + target_height > height) {
                result.error = "The target does not fit in the goal row";
                return result;
            }
            y0 = y1 = static_cast<u8>(goal_y);
        } else {
            // Vertical target: it can only move along its column.
            if (goal_x + target_width > width) {
                result.error = "The target does not fit in the goal column";
                return result;
            }
            x0 = x1 = static_cast<u8>(goal_x);
        }
    }

    puzzle_space_config config;
    config.width = static_cast<u8>(width);
    config.height = static_cast<u8>(height);
    config.goal_x = static_cast<u8>(goal_x);
    config.goal_y = static_cast<u8>(goal_y);
    config.restricted = board.get_restricted();
    if (wall_options.inventory) {
        const std::vector<block> rectangles = board.wall_rectangles();
        if (rectangles.empty()) {
            result.error = "The board has no wall shapes to use as an inventory";
            return result;
        }
        blockset2 wall_inventory;
        for (const block shape : rectangles) {
            wall_inventory.insert(block(0, 0, shape.get_width(), shape.get_height(), false, false));
        }
        const size_t cell_limit = static_cast<size_t>(width) * height;
        const size_t max_walls = std::min(wall_options.max_walls, cell_limit);
        if (wall_options.min_walls > max_walls) {
            result.error = std::format("Minimum walls ({}) cannot exceed maximum walls ({})",
                                       wall_options.min_walls, max_walls);
            return result;
        }
        config.wall_inventory_enabled = true;
        config.wall_inventory = std::move(wall_inventory);
        config.min_walls = wall_options.min_walls;
        config.max_walls = max_walls;
        config.walls = 0;
    } else {
        config.walls = board.wall_mask();
    }
    config.target = *target;
    config.inventory = std::move(inventory);
    config.target_positions = {x0, y0, x1, y1};
    config.max_blocks = blocks;
    config.min_blocks = blocks_min;
    config.min_moves = std::max(0, min_moves);

    result.config = std::move(config);
    return result;
}

auto run_puzzle_space_search(const puzzle_space_config& config, puzzle_space_progress* progress,
                             const std::stop_token stop, const threadpool pool,
                             const size_t batch_state_budget) -> puzzle_space_result
{
    puzzle_space_progress local_progress;
    if (progress == nullptr) {
        progress = &local_progress;
    }

    std::stop_source internal_stop;
    std::stop_callback forward_stop(stop, [&] { internal_stop.request_stop(); });
    const std::stop_token token = internal_stop.get_token();

    puzzle_space_result result;
    result.config = config;
    const auto search_start = std::chrono::steady_clock::now();

    const auto set_phase = [&](const puzzle_space_phase phase)
    { progress->phase.store(phase, std::memory_order_relaxed); };

    if (config.max_blocks < 1 || config.min_blocks < 1 || config.min_blocks > config.max_blocks ||
        config.inventory.empty() ||
        (config.wall_inventory_enabled &&
         (config.wall_inventory.empty() || config.min_walls > config.max_walls))) {
        result.error = "Invalid puzzle-space configuration";
        set_phase(puzzle_space_phase::failed);
        return result;
    }

    infoln("Puzzle-space search started: {}x{} board, goal ({},{}), {}, target {}x{}, blocks "
           "{}..{}, min {} moves",
           config.width, config.height, config.goal_x, config.goal_y,
           config.restricted ? "restricted" : "free", config.target.get_width(),
           config.target.get_height(), config.min_blocks, config.max_blocks, config.min_moves);

    set_phase(puzzle_space_phase::inventories);
    placement_space space(config, token);
    if (token.stop_requested()) {
        result.cancelled = true;
        set_phase(puzzle_space_phase::cancelled);
        return result;
    }
    if (!space.error().empty()) {
        result.error = space.error();
        set_phase(puzzle_space_phase::failed);
        return result;
    }
    std::vector<placement_partition>& partitions = space.partitions();
    progress->inventories.store(partitions.size(), std::memory_order_relaxed);
    progress->wall_layouts.store(space.wall_layout_count(), std::memory_order_relaxed);
    progress->fixed_bytes.store(space.fixed_bytes(), std::memory_order_relaxed);

    traceln("Puzzle-space phase inventories: {} partitions, {} fixed bytes", partitions.size(),
            format_memory(space.fixed_bytes()));

    // ---------------------------------------------------------------------
    // Exact counting pass
    // ---------------------------------------------------------------------
    const auto count_start = std::chrono::steady_clock::now();
    set_phase(puzzle_space_phase::counting);

    std::atomic<size_t> total_placements{0};
    std::atomic<size_t> partitions_with_goal{0};
    std::atomic<bool> count_cancelled{false};
    progress->counted_partitions.store(0, std::memory_order_relaxed);
    progress->counted_placements.store(0, std::memory_order_relaxed);

    run_parallel(pool, partitions.size(),
                 [&](const size_t index)
                 {
                     if (token.stop_requested()) {
                         count_cancelled.store(true, std::memory_order_relaxed);
                         return;
                     }
                     bool cancelled = false;
                     const auto [count, has_goal] = space.count(index, token, cancelled);
                     if (cancelled) {
                         count_cancelled.store(true, std::memory_order_relaxed);
                         return;
                     }
                     partitions[index].placements = count;
                     partitions[index].has_goal = has_goal;
                     total_placements.fetch_add(count, std::memory_order_relaxed);
                     if (has_goal) {
                         partitions_with_goal.fetch_add(1, std::memory_order_relaxed);
                     }
                     progress->counted_placements.fetch_add(count, std::memory_order_relaxed);
                     progress->counted_partitions.fetch_add(1, std::memory_order_relaxed);
                 });

    progress->candidates_total.store(total_placements.load(std::memory_order_relaxed),
                                     std::memory_order_relaxed);
    progress->eta_seconds.store(0, std::memory_order_relaxed);

    traceln(
        "Puzzle-space phase counting: {:.2f}ms ({} placements, {} partitions with goals)",
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - count_start)
            .count(),
        format_count(total_placements.load()), partitions_with_goal.load());

    if (count_cancelled.load(std::memory_order_relaxed) || token.stop_requested()) {
        result.cancelled = true;
        set_phase(puzzle_space_phase::cancelled);
        return result;
    }

    if (total_placements.load(std::memory_order_relaxed) == 0) {
        set_phase(puzzle_space_phase::done);
        return result;
    }

    // ---------------------------------------------------------------------
    // Memory projection and batch plan
    // ---------------------------------------------------------------------
    const size_t key_bytes = space.key_bytes(config.max_blocks);
    // Calibrated for the two-bit sweep: keys + index + two bitsets + the
    // component/frontier working set + the collected goal ids (4 B per goal, and
    // at most about a fifth of the states are goals for the shipped rulesets).
    // The giant-partition path uses a little more (union-find, distances), which
    // the 10% projection margin covers.
    const size_t bytes_per_state = key_bytes + 16;

    std::vector<size_t> order(partitions.size());
    std::iota(order.begin(), order.end(), size_t{0});
    std::ranges::sort(order, [&](const size_t a, const size_t b)
                      { return partitions[a].placements > partitions[b].placements; });

    // Partitions are processed largest first. Consecutive partitions are grouped
    // into a batch while they fit BATCH_STATE_BUDGET; a partition that alone
    // exceeds the budget runs with intra-partition parallelism and keeps the
    // pool busy with the smallest remaining partitions while its serial index is
    // built.
    const bool can_parallelize = pool && *pool && (*pool)->get_thread_count() > 1;
    const size_t thread_count = can_parallelize ? (*pool)->get_thread_count() : 1;
    const size_t total = total_placements.load(std::memory_order_relaxed);
    const size_t batch_budget = batch_state_budget > 0 ? batch_state_budget : BATCH_STATE_BUDGET;

    const size_t largest_partition = order.empty() ? 0 : partitions[order.front()].placements;
    // While a giant partition builds its index, the pool works on smaller ones,
    // one per worker. The projection covers the giant plus one batch worth of
    // helpers; the overlay is the authoritative live number.
    const size_t peak_states = std::min(total, largest_partition + batch_budget);

    const size_t fixed_bytes = space.fixed_bytes();
    const size_t estimated_peak = (fixed_bytes + peak_states * bytes_per_state) * 11 / 10;

    // The live figures start at zero and are published per running partition.
    // The one-time estimate also seeds the projected peak until the observed
    // in-flight peak overtakes it.
    progress->cache_bytes.store(0, std::memory_order_relaxed);
    progress->live_states.store(0, std::memory_order_relaxed);
    progress->projected_peak_bytes.store(estimated_peak, std::memory_order_relaxed);

    infoln("Puzzle-space search: {} partitions, {} placements, {} per state, projected peak {}",
           partitions.size(), format_count(total), format_memory(bytes_per_state),
           format_gb(estimated_peak));

    // ---------------------------------------------------------------------
    // Exploration: one partition at a time per worker, no shared cache
    // ---------------------------------------------------------------------
    const auto explore_start = std::chrono::steady_clock::now();
    set_phase(puzzle_space_phase::exploring);
    for (std::atomic<u64>& slot : progress->stage_slots) {
        slot.store(0, std::memory_order_relaxed);
    }
    for (std::atomic<size_t>& states : progress->stage_slot_states) {
        states.store(0, std::memory_order_relaxed);
    }

    std::mutex result_mtx;
    std::vector<puzzle_space_cluster> clusters;
    std::atomic<size_t> done{0};
    std::atomic<size_t> winnable{0};
    std::atomic<size_t> unwinnable{0};
    std::atomic<bool> explore_cancelled{false};
    std::atomic<size_t> work{0};
    std::atomic<size_t> enumerated{0};
    phase_times times;

    explore_shared shared{
        space,     config,   token,      result_mtx,    clusters,
        done,      winnable, unwinnable, explore_cancelled,
        *progress, work,     enumerated, explore_start, times,
    };
    shared.bytes_per_state = bytes_per_state;

    // Two-tier dynamic scheduling:
    //  - Tier 1 (large partitions): enumerate a memory-budgeted group in parallel,
    //    then run whole-pool parallel sharded index construction and parallel
    //    goal-labeled BFS + aggregation on each partition, freeing immediately.
    //  - Tier 2 (small/medium partitions): all workers dynamically drain the
    //    remaining queue largest-first with zero batch barriers.
    const size_t tier1_threshold = can_parallelize
        ? std::min<size_t>(500'000, std::max<size_t>(LARGE_PARTITION_THRESHOLD,
                                                     batch_budget / thread_count))
        : std::numeric_limits<size_t>::max();

    size_t split = 0;
    while (split < order.size() && partitions[order[split]].placements >= tier1_threshold) {
        ++split;
    }

    // Tier 1: large partitions (whole-pool parallel index + BFS + aggregation).
    size_t pos = 0;
    while (pos < split && !stop_requested(shared)) {
        size_t end = pos;
        size_t sum = 0;
        while (end < split) {
            const size_t placements = partitions[order[end]].placements;
            if (end > pos && sum + placements > batch_budget) {
                break;
            }
            sum += placements;
            ++end;
            if (sum >= batch_budget) {
                break;
            }
        }

        const size_t group_size = end - pos;
        std::vector<std::unique_ptr<built_partition>> enumerated_group(group_size);
        {
            const active_partition_scope active(progress->active_partitions);
            run_parallel(pool, group_size,
                         [&](const size_t k)
                         {
                             enumerated_group[k] =
                                 enumerate_partition(shared, order[pos + k], true);
                         });
        }

        for (size_t k = 0; k < group_size; ++k) {
            if (stop_requested(shared)) {
                break;
            }
            if (!enumerated_group[k]) {
                continue;
            }
            const active_partition_scope active(progress->active_partitions);
            const size_t part_idx = order[pos + k];
            if (index_partition(shared, part_idx, *enumerated_group[k], thread_count, pool)) {
                explore_partition(shared, part_idx, *enumerated_group[k], pool, thread_count);
            }
            enumerated_group[k].reset();
        }
        pos = end;
    }

    // Tier 2: remaining small/medium partitions drained dynamically without barriers.
    if (split < order.size() && !stop_requested(shared)) {
        const size_t remaining = order.size() - split;
        if (!can_parallelize) {
            for (size_t i = split; i < order.size(); ++i) {
                if (stop_requested(shared)) {
                    break;
                }
                process_partition_serial(shared, order[i], 0);
            }
        } else {
            const size_t largest_t2 = std::max<size_t>(1, partitions[order[split]].placements);
            const size_t max_workers = std::min<size_t>(
                remaining, std::min<size_t>(thread_count, std::max<size_t>(1, batch_budget / largest_t2)));
            std::atomic<size_t> next{split};
            (*pool)
                ->submit_loop(
                    0, max_workers,
                    [&](const size_t slot)
                    {
                        while (!shared.stop.stop_requested()) {
                            const size_t i = next.fetch_add(1, std::memory_order_relaxed);
                            if (i >= order.size()) {
                                break;
                            }
                            process_partition_serial(shared, order[i], slot);
                        }
                    },
                    0)
                .wait();
        }
    }

    if (explore_cancelled.load(std::memory_order_relaxed) || token.stop_requested()) {
        result.cancelled = true;
        set_phase(puzzle_space_phase::cancelled);
        infoln(
            "Puzzle-space search cancelled after {:.2f}s",
            std::chrono::duration<double>(std::chrono::steady_clock::now() - search_start).count());
        return result;
    }

    // ---------------------------------------------------------------------
    // Finish
    // ---------------------------------------------------------------------
    set_phase(puzzle_space_phase::finishing);
    result.clusters = std::move(clusters);
    sort_puzzle_space_clusters(result.clusters, puzzle_space_sort::most_moves);

    progress->candidates_done.store(total_placements.load(std::memory_order_relaxed),
                                    std::memory_order_relaxed);
    progress->states_explored.store(total_placements.load(std::memory_order_relaxed),
                                    std::memory_order_relaxed);
    progress->clusters_found.store(result.clusters.size(), std::memory_order_relaxed);
    progress->result_bytes.store(result.clusters.size() *
                                     (sizeof(puzzle_space_cluster) + 2 * sizeof(puzzle) + 32),
                                 std::memory_order_relaxed);
    progress->eta_seconds.store(0, std::memory_order_relaxed);

    const double total_seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - search_start).count();
    infoln("Puzzle-space search finished: {} clusters with at least {} moves, {} placements, "
           "{:.2f}s",
           result.clusters.size(), config.min_moves, format_count(done.load()), total_seconds);

    if (log_enabled(2)) {
        const auto ms = [](const std::atomic<std::int64_t>& value)
        { return static_cast<double>(value.load(std::memory_order_relaxed)) / 1'000'000.0; };
        const double total_ms = ms(times.enumerate) + ms(times.index) + ms(times.components) +
            ms(times.bfs) + ms(times.aggregate) + ms(times.repr);
        const auto share = [&](const std::atomic<std::int64_t>& value)
        { return total_ms > 0.0 ? 100.0 * ms(value) / total_ms : 0.0; };
        traceln("Puzzle-space phase totals (CPU): enumerate {:.0f}ms ({:.0f}%), index {:.0f}ms "
                "({:.0f}%), components {:.0f}ms ({:.0f}%), bfs {:.0f}ms ({:.0f}%), aggregate "
                "{:.0f}ms ({:.0f}%), repr {:.0f}ms ({:.0f}%)",
                ms(times.enumerate), share(times.enumerate), ms(times.index), share(times.index),
                ms(times.components), share(times.components), ms(times.bfs), share(times.bfs),
                ms(times.aggregate), share(times.aggregate), ms(times.repr), share(times.repr));
    }

    set_phase(puzzle_space_phase::done);
    return result;
}
