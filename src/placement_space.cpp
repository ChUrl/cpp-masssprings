#include "placement_space.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <functional>
#include <numeric>
#include <ranges>
#include <tuple>

namespace
{
using placement_detail::load_le64;
using placement_detail::mix64;

struct key_words
{
    u64 lo = 0;
    u64 hi = 0;
};

inline auto load_key(const u8* key, const size_t bytes) -> key_words
{
    key_words words;
    words.lo = load_le64(key, std::min<size_t>(8, bytes));
    if (bytes > 8) {
        words.hi = load_le64(key + 8, bytes - 8);
    }
    return words;
}

inline auto store_key(const key_words& words, const size_t bytes, u8* key) -> void
{
    std::memcpy(key, &words.lo, std::min<size_t>(8, bytes));
    if (bytes > 8) {
        std::memcpy(key + 8, &words.hi, bytes - 8);
    }
}

inline auto get_cell(const key_words& words, const int bit) -> u8
{
    u64 value = bit < 64 ? words.lo >> bit : words.hi >> (bit - 64);
    if (bit < 64 && bit + 6 > 64) {
        value |= words.hi << (64 - bit);
    }
    return static_cast<u8>(value & 0x3f);
}

inline auto set_cell(key_words& words, const int bit, const u8 cell) -> void
{
    const u64 value = cell;
    if (bit < 64) {
        words.lo |= value << bit;
        if (bit + 6 > 64) {
            words.hi |= value >> (64 - bit);
        }
    } else {
        words.hi |= value << (bit - 64);
    }
}

constexpr u8 ALL_DIRS = nor | eas | sou | wes;

auto next_power_of_two(size_t value) -> size_t
{
    size_t result = 16;
    while (result < value) {
        result <<= 1;
    }
    return result;
}

auto floor_power_of_two(size_t value) -> size_t
{
    size_t result = 1;
    while (result <= value / 2) {
        result <<= 1;
    }
    return result;
}

auto repr_less(const std::array<u64, 4>& a, const std::array<u64, 4>& b) -> bool
{
    for (int i = 3; i >= 0; --i) {
        if (a[i] < b[i]) {
            return true;
        }
        if (a[i] > b[i]) {
            return false;
        }
    }
    return false;
}
} // namespace

// ---------------------------------------------------------------------------
// placement_table
// ---------------------------------------------------------------------------

placement_table::placement_table(const size_t expected, const size_t bytes)
    : bytes_(std::max<size_t>(1, bytes))
{
    keys_.reserve(expected * bytes_);
}

auto placement_table::insert(const u8* key) -> u32
{
    const auto id = static_cast<u32>(size_);
    const size_t offset = keys_.size();
    keys_.resize(offset + bytes_);
    std::memcpy(keys_.data() + offset, key, bytes_);
    ++size_;
    built_ = false;
    return id;
}

namespace
{
constexpr size_t INDEX_CHECK_INTERVAL = 1 << 14;
constexpr size_t INDEX_REPORT_INTERVAL = 1 << 10;
constexpr size_t INDEX_PERMILLE_BUCKETS = 80;
constexpr size_t INDEX_PERMILLE_PLACEMENT = 620;
constexpr size_t PARALLEL_SHARD_COUNT = 64;
constexpr size_t PARALLEL_SHARD_THRESHOLD = 65'536;

auto index_permille(const size_t base, const size_t span, const size_t done, const size_t total)
    -> size_t
{
    return base + (total == 0 ? span : span * std::min(done, total) / total);
}
} // namespace

auto placement_table::build_shard(shard& s, const u8* src_keys, u8* dst_keys,
                                  const size_t shard_count, const std::stop_token& stop,
                                  const index_progress_fn report, void* context) const -> bool
{
    const auto publish = [report, context](const size_t done, const size_t total)
    {
        if (report != nullptr) {
            report(context, done, total);
        }
    };

    if (shard_count == 0) {
        s.bucket_mask = 0;
        s.slot_mask = 0;
        s.displacements.assign(1, 0);
        s.occupied.assign(1, 0);
        s.rank_prefix.assign(2, 0);
        return true;
    }

    const size_t bucket_count =
        std::max<size_t>(1, floor_power_of_two(std::max<size_t>(1, shard_count / 4)));
    s.bucket_mask = static_cast<u32>(bucket_count - 1);

    // Cache h0 once for this shard: eliminates redundant mix64 calls across
    // histogram, bucket scatter, displacement search, and final key scatter.
    std::vector<u64> h0s(shard_count);
    std::vector<u32> offsets(bucket_count + 1, 0);
    for (u32 id = 0; id < shard_count; ++id) {
        if ((id & (INDEX_CHECK_INTERVAL - 1)) == 0) {
            if (stop.stop_requested()) {
                return false;
            }
            publish(index_permille(0, INDEX_PERMILLE_BUCKETS, id, shard_count), 1000);
        }
        const u64 h0 = hash_key(src_keys + static_cast<size_t>(id) * bytes_, master_seed_);
        h0s[id] = h0;
        ++offsets[(h0 & s.bucket_mask) + 1];
    }
    for (size_t i = 1; i < offsets.size(); ++i) {
        offsets[i] += offsets[i - 1];
    }
    std::vector<u32> order(shard_count);
    {
        std::vector<u32> cursor(offsets.begin(), offsets.end());
        for (u32 id = 0; id < shard_count; ++id) {
            const size_t bucket = h0s[id] & s.bucket_mask;
            order[cursor[bucket]++] = id;
        }
    }
    publish(INDEX_PERMILLE_BUCKETS, 1000);

    // Sort buckets by size descending so the hardest buckets are placed first.
    std::vector<u32> bucket_order(bucket_count);
    {
        size_t max_size = 0;
        for (size_t bucket = 0; bucket < bucket_count; ++bucket) {
            max_size = std::max(max_size, size_t(offsets[bucket + 1] - offsets[bucket]));
        }
        std::vector<size_t> start(max_size + 2, 0);
        for (size_t bucket = 0; bucket < bucket_count; ++bucket) {
            ++start[size_t(offsets[bucket + 1] - offsets[bucket]) + 1];
        }
        for (size_t size = 1; size < start.size(); ++size) {
            start[size] += start[size - 1];
        }
        for (size_t bucket = 0; bucket < bucket_count; ++bucket) {
            const size_t size = size_t(offsets[bucket + 1] - offsets[bucket]);
            bucket_order[start[size]++] = static_cast<u32>(bucket);
        }
    }

    size_t slots = next_power_of_two(std::max<size_t>(16, shard_count * 2));
    size_t placement_round = 0;
    std::vector<u64> steps(shard_count);
    std::vector<u32> candidates;
    std::vector<u64> bases;
    std::vector<u64> step_vals;

    for (int grow = 0; grow < 4; ++grow, slots <<= 1) {
        s.slot_mask = static_cast<u32>(slots - 1);
        for (int attempt = 0; attempt < 8; ++attempt, ++placement_round) {
            if (stop.stop_requested()) {
                return false;
            }
            s.slot_seed = master_seed_ + 0x9e3779b97f4a7c15ull * static_cast<u64>(attempt + 1);
            for (u32 id = 0; id < shard_count; ++id) {
                steps[id] = hash_key(src_keys + static_cast<size_t>(id) * bytes_, s.slot_seed);
            }

            s.displacements.assign(bucket_count, 0);
            s.occupied.assign((slots + 63) / 64, 0);

            bool failed = false;
            for (size_t step = 0; step < bucket_count && !failed; ++step) {
                const size_t bucket = bucket_order[bucket_count - 1 - step];
                if ((step & (INDEX_CHECK_INTERVAL - 1)) == 0 && stop.stop_requested()) {
                    return false;
                }
                if (report != nullptr && (step & (INDEX_REPORT_INTERVAL - 1)) == 0) {
                    const size_t placed = placement_round * bucket_count + step;
                    publish(index_permille(INDEX_PERMILLE_BUCKETS, INDEX_PERMILLE_PLACEMENT, placed,
                                           placed + bucket_count),
                            1000);
                }
                const u32 begin = offsets[bucket];
                const u32 end = offsets[bucket + 1];
                if (begin == end) {
                    continue;
                }
                const u32 bucket_size = end - begin;
                candidates.resize(bucket_size);
                bases.resize(bucket_size);
                step_vals.resize(bucket_size);
                for (u32 j = 0; j < bucket_size; ++j) {
                    const u32 key_id = order[begin + j];
                    bases[j] = h0s[key_id] >> 20;
                    step_vals[j] = steps[key_id];
                }

                bool placed = false;
                for (u32 displacement = 0; displacement < 2048; ++displacement) {
                    bool ok = true;
                    for (u32 j = 0; j < bucket_size; ++j) {
                        const auto pos = static_cast<u32>(
                            (bases[j] + u64(displacement) * step_vals[j]) & s.slot_mask);
                        if (((s.occupied[pos >> 6] >> (pos & 63)) & 1u) != 0) {
                            ok = false;
                            break;
                        }
                        for (u32 k = 0; k < j; ++k) {
                            if (candidates[k] == pos) {
                                ok = false;
                                break;
                            }
                        }
                        if (!ok) {
                            break;
                        }
                        candidates[j] = pos;
                    }

                    if (ok) {
                        for (u32 j = 0; j < bucket_size; ++j) {
                            s.occupied[candidates[j] >> 6] |= u64(1) << (candidates[j] & 63);
                        }
                        s.displacements[bucket] = displacement;
                        placed = true;
                        break;
                    }
                }
                if (!placed) {
                    failed = true;
                }
            }
            if (failed) {
                continue;
            }
            publish(INDEX_PERMILLE_BUCKETS + INDEX_PERMILLE_PLACEMENT, 1000);

            s.rank_prefix.assign((slots + 63) / 64 + 1, 0);
            u32 running = 0;
            for (size_t word = 0; word < s.occupied.size(); ++word) {
                s.rank_prefix[word] = running;
                running += static_cast<u32>(std::popcount(s.occupied[word]));
            }
            s.rank_prefix[s.occupied.size()] = running;
            if (running != shard_count) {
                continue;
            }

            // Scatter shard keys directly into rank order using cached h0s and steps
            // (zero additional mix64 calls).
            const size_t remap_base = INDEX_PERMILLE_BUCKETS + INDEX_PERMILLE_PLACEMENT;
            const size_t remap_span = 1000 - remap_base;
            for (u32 id = 0; id < shard_count; ++id) {
                if (report != nullptr && (id & (INDEX_CHECK_INTERVAL - 1)) == 0) {
                    if (stop.stop_requested()) {
                        return false;
                    }
                    publish(index_permille(remap_base, remap_span, id, shard_count), 1000);
                }
                const u64 h0 = h0s[id];
                const size_t bucket = h0 & s.bucket_mask;
                const u64 pos =
                    ((h0 >> 20) + s.displacements[bucket] * steps[id]) & s.slot_mask;
                const size_t word = pos >> 6;
                const size_t bit = pos & 63;
                const u32 local_rank = s.rank_prefix[word] +
                    static_cast<u32>(std::popcount(s.occupied[word] & ((u64(1) << bit) - 1)));
                std::memcpy(dst_keys + static_cast<size_t>(local_rank) * bytes_,
                            src_keys + static_cast<size_t>(id) * bytes_, bytes_);
            }
            return true;
        }
    }

    return false;
}

auto placement_table::build_index(std::vector<u32>* ids_to_remap, const std::stop_token stop,
                                  const index_progress_fn report, void* context,
                                  const threadpool pool) -> bool
{
    built_ = false;
    shards_.clear();
    shard_mask_ = 0;

    const auto publish = [report, context](const size_t done, const size_t total)
    {
        if (report != nullptr) {
            report(context, done, total);
        }
    };

    const size_t count = size_;
    if (count == 0) {
        built_ = true;
        return true;
    }

    const bool use_parallel = pool && *pool && (*pool)->get_thread_count() >= 2 &&
        count >= PARALLEL_SHARD_THRESHOLD;

    if (!use_parallel) {
        shards_.resize(1);
        shards_[0].base_id = 0;
        shards_[0].count = static_cast<u32>(count);
        std::vector<u8> permuted(keys_.size());
        if (!build_shard(shards_[0], keys_.data(), permuted.data(), count, stop, report, context)) {
            return false;
        }
        if (ids_to_remap != nullptr) {
            for (u32& id : *ids_to_remap) {
                id = lookup(key(id));
            }
        }
        keys_.swap(permuted);
        publish(1000, 1000);
        built_ = true;
        return true;
    }

    // Parallel 64-shard CHD construction: each shard fits inside per-core L2 cache
    // and builds completely independently across the thread pool.
    constexpr size_t NUM_SHARDS = PARALLEL_SHARD_COUNT;
    shards_.assign(NUM_SHARDS, {});
    shard_mask_ = NUM_SHARDS - 1;
    const size_t workers = (*pool)->get_thread_count();

    // Pass 1a: parallel per-shard histogram.
    std::vector<std::array<u32, NUM_SHARDS>> local_hist(workers);
    for (auto& h : local_hist) {
        h.fill(0);
    }
    (*pool)
        ->submit_loop(0, workers,
                      [&](const size_t w)
                      {
                          const size_t start = w * count / workers;
                          const size_t end = (w + 1) * count / workers;
                          auto& hist = local_hist[w];
                          for (size_t id = start; id < end; ++id) {
                              const u64 h0 = hash_key(key(static_cast<u32>(id)), master_seed_);
                              ++hist[(h0 >> 58) & shard_mask_];
                          }
                      },
                      0)
        .wait();
    if (stop.stop_requested()) {
        return false;
    }

    std::vector<std::array<u32, NUM_SHARDS>> write_pos(workers);
    u32 running_base = 0;
    for (size_t s = 0; s < NUM_SHARDS; ++s) {
        shards_[s].base_id = running_base;
        u32 shard_total = 0;
        for (size_t w = 0; w < workers; ++w) {
            write_pos[w][s] = running_base + shard_total;
            shard_total += local_hist[w][s];
        }
        shards_[s].count = shard_total;
        running_base += shard_total;
    }
    publish(50, 1000);

    // Pass 1b: parallel scatter into contiguous per-shard ranges.
    std::vector<u8> sharded_keys(keys_.size());
    (*pool)
        ->submit_loop(0, workers,
                      [&](const size_t w)
                      {
                          const size_t start = w * count / workers;
                          const size_t end = (w + 1) * count / workers;
                          auto& pos = write_pos[w];
                          for (size_t id = start; id < end; ++id) {
                              const u8* src = key(static_cast<u32>(id));
                              const u64 h0 = hash_key(src, master_seed_);
                              const u32 dst = pos[(h0 >> 58) & shard_mask_]++;
                              std::memcpy(sharded_keys.data() + static_cast<size_t>(dst) * bytes_,
                                          src, bytes_);
                          }
                      },
                      0)
        .wait();
    if (stop.stop_requested()) {
        return false;
    }
    publish(120, 1000);

    // Pass 2: build all 64 shards independently in parallel.
    std::atomic<size_t> next_shard{0};
    std::atomic<size_t> done_shards{0};
    std::atomic<bool> any_failed{false};
    (*pool)
        ->submit_loop(0, std::min(workers, NUM_SHARDS),
                      [&](size_t)
                      {
                          std::vector<u8> shard_dst;
                          while (!any_failed.load(std::memory_order_relaxed)) {
                              const size_t s = next_shard.fetch_add(1, std::memory_order_relaxed);
                              if (s >= NUM_SHARDS) {
                                  break;
                              }
                              const size_t sc = shards_[s].count;
                              const size_t byte_off =
                                  static_cast<size_t>(shards_[s].base_id) * bytes_;
                              const size_t byte_len = sc * bytes_;
                              shard_dst.resize(byte_len);
                              if (!build_shard(shards_[s], sharded_keys.data() + byte_off,
                                               shard_dst.data(), sc, stop)) {
                                  any_failed.store(true, std::memory_order_relaxed);
                                  break;
                              }
                              if (byte_len > 0) {
                                  std::memcpy(sharded_keys.data() + byte_off, shard_dst.data(),
                                              byte_len);
                              }
                              const size_t finished =
                                  done_shards.fetch_add(1, std::memory_order_relaxed) + 1;
                              publish(index_permille(120, 830, finished, NUM_SHARDS), 1000);
                          }
                      },
                      0)
        .wait();
    if (any_failed.load(std::memory_order_relaxed) || stop.stop_requested()) {
        return false;
    }

    // Pass 3: remap goal ids in parallel from original keys_ before swapping.
    if (ids_to_remap != nullptr && !ids_to_remap->empty()) {
        const size_t n_remap = ids_to_remap->size();
        (*pool)
            ->submit_loop(0, workers,
                          [&](const size_t w)
                          {
                              const size_t start = w * n_remap / workers;
                              const size_t end = (w + 1) * n_remap / workers;
                              for (size_t i = start; i < end; ++i) {
                                  u32& id = (*ids_to_remap)[i];
                                  id = lookup(key(id));
                              }
                          },
                          0)
            .wait();
    }

    keys_.swap(sharded_keys);
    publish(1000, 1000);
    built_ = true;
    return true;
}

auto placement_table::key_equal(const u8* a, const u8* b) const -> bool
{
    return bytes_ <= 8 ? load_le64(a, bytes_) == load_le64(b, bytes_)
                       : std::memcmp(a, b, bytes_) == 0;
}

auto placement_table::find(const u8* key) const -> std::optional<u32>
{
    if (!built_ || size_ == 0) {
        return std::nullopt;
    }
    const u32 id = lookup(key);
    if (id < size_ && key_equal(key, this->key(id))) {
        return id;
    }
    return std::nullopt;
}

auto placement_table::size() const -> size_t
{
    return size_;
}

auto placement_table::bytes() const -> size_t
{
    return bytes_;
}

auto placement_table::index_built() const -> bool
{
    return built_;
}

// ---------------------------------------------------------------------------
// placement_space
// ---------------------------------------------------------------------------

placement_space::placement_space(const puzzle_space_config& config, const std::stop_token stop)
    : width_(config.width), height_(config.height),
      cells_(static_cast<int>(config.width) * config.height), restricted_(config.restricted),
      goal_x_(config.goal_x), goal_y_(config.goal_y),
      goal_cell_(static_cast<int>(config.goal_y) * config.width + config.goal_x),
      target_area_(config.target.get_width() * config.target.get_height())
{
    const u64 board_mask = cells_ >= 64 ? ~u64{0} : ((u64{1} << cells_) - 1);

    if (config.wall_inventory_enabled) {
        if (config.wall_inventory.empty()) {
            error_ = "No wall shapes were provided for the wall inventory";
            return;
        }
        if (config.walls != 0) {
            error_ = "Fixed walls and a wall inventory are mutually exclusive";
            return;
        }
        wall_layout_space wall_space(config.width, config.height, config.wall_inventory,
                                     config.min_walls, config.max_walls, stop);
        if (wall_space.cancelled()) {
            error_ = "Wall layout enumeration cancelled";
            return;
        }
        if (!wall_space.error().empty()) {
            error_ = wall_space.error();
            return;
        }
        layouts_ = wall_space.layouts();
    } else {
        wall_layout fixed;
        fixed.mask = config.walls & board_mask;
        layouts_.push_back(fixed);
    }

    // Shape 0 is the target, followed by the inventory in a deterministic order.
    placement_shape target_shape;
    target_shape.shape = config.target;
    target_shape.width = config.target.get_width();
    target_shape.height = config.target.get_height();
    target_shape.target = true;
    target_shape.dirs = shape_dirs(config.target);
    shapes_.push_back(target_shape);

    std::vector<block> inventory;
    inventory.reserve(config.inventory.size());
    for (const block b : config.inventory) {
        inventory.push_back(block(0, 0, b.get_width(), b.get_height(), false, false));
    }
    std::ranges::sort(inventory,
                      [](const block a, const block b)
                      {
                          return std::tuple(a.get_height(), a.get_width()) <
                              std::tuple(b.get_height(), b.get_width());
                      });
    // Remove duplicate shapes defensively; the blockset2 should already do this.
    inventory.erase(std::unique(inventory.begin(), inventory.end()), inventory.end());

    for (const block b : inventory) {
        placement_shape shape;
        shape.shape = b;
        shape.width = b.get_width();
        shape.height = b.get_height();
        shape.target = false;
        shape.dirs = shape_dirs(b);
        shapes_.push_back(shape);
    }

    // The target may be placed anywhere its movement rules can reach. This is
    // the same range make_puzzle_space_config() derives; recomputing it makes
    // the candidate set closed under moves even if target_positions were set
    // more narrowly by a caller.
    int x0 = 0;
    int y0 = 0;
    int x1 = width_ - target_shape.width;
    int y1 = height_ - target_shape.height;
    if (restricted_ && target_shape.width != target_shape.height) {
        if (target_shape.width > target_shape.height) {
            y0 = y1 = goal_y_;
        } else {
            x0 = x1 = goal_x_;
        }
    }
    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            target_range_mask_ |= u64{1} << (y * width_ + x);
        }
    }

    for (wall_layout& layout : layouts_) {
        layout.mask &= board_mask;
        layout.wall_cells = static_cast<int>(std::popcount(layout.mask));
        layout.free_cells = cells_ - layout.wall_cells;
        layout.target_allowed = target_range_mask_ & ~layout.mask;
        layout.target_last_cell = layout.target_allowed == 0
            ? -1
            : 63 - static_cast<int>(std::countl_zero(layout.target_allowed));
    }

    build_masks();
    build_partitions(config);
}

auto placement_space::layouts() const -> const std::vector<wall_layout>&
{
    return layouts_;
}

auto placement_space::wall_layout_count() const -> size_t
{
    return layouts_.size();
}

auto placement_space::error() const -> const std::string&
{
    return error_;
}

auto placement_space::shape_dirs(const block& b) const -> u8
{
    if (!restricted_) {
        return ALL_DIRS;
    }
    if (b.get_width() > b.get_height()) {
        return eas | wes;
    }
    if (b.get_height() > b.get_width()) {
        return nor | sou;
    }
    return ALL_DIRS;
}

auto placement_space::build_masks() -> void
{
    for (placement_shape& shape : shapes_) {
        for (int cell = 0; cell < cells_; ++cell) {
            const int x = cell % width_;
            const int y = cell / width_;
            if (x + shape.width > width_ || y + shape.height > height_) {
                continue;
            }
            u64 mask = 0;
            for (int dy = 0; dy < shape.height; ++dy) {
                for (int dx = 0; dx < shape.width; ++dx) {
                    mask |= u64(1) << ((y + dy) * width_ + x + dx);
                }
            }
            shape.masks[static_cast<size_t>(cell)] = mask;

            // Fold the movement rules and the board bounds into the move list, so
            // for_each_move() needs neither x/y, nor a direction switch, nor an
            // illegal-move test.
            placement_moves& moves = shape.moves[static_cast<size_t>(cell)];
            for (int dir = 0; dir < 4; ++dir) {
                if ((shape.dirs & (1u << dir)) == 0) {
                    continue;
                }
                int target_x = x;
                int target_y = y;
                switch (dir) {
                case 0: // nor
                    --target_y;
                    break;
                case 1: // eas
                    ++target_x;
                    break;
                case 2: // sou
                    ++target_y;
                    break;
                default: // wes
                    --target_x;
                    break;
                }
                const bool fits = target_x >= 0 && target_y >= 0 &&
                    target_x + shape.width <= width_ && target_y + shape.height <= height_;
                if (fits) {
                    moves.target[moves.count++] =
                        static_cast<std::int8_t>(target_y * width_ + target_x);
                }
            }
        }
    }
}

auto placement_space::build_partitions(const puzzle_space_config& config) -> void
{
    const int max_other = static_cast<int>(config.max_blocks) - 1;
    const int min_other = std::max(1, static_cast<int>(std::max<size_t>(1, config.min_blocks)) - 1);
    if (max_other < min_other || shapes_.size() < 2) {
        return;
    }

    const int inventory_shapes = static_cast<int>(shapes_.size()) - 1;
    std::vector<u8> counts(static_cast<size_t>(inventory_shapes), 0);

    const std::function<void(int, int, int, size_t, int)> generate =
        [&](const int shape_index, const int used_blocks, const int used_area,
            const size_t layout_index, const int available_area)
    {
        if (shape_index == inventory_shapes) {
            if (used_blocks >= min_other && used_blocks <= max_other) {
                placement_partition partition;
                partition.counts = counts;
                partition.wall_layout = static_cast<u32>(layout_index);
                partition.wall_pieces = layouts_[layout_index].pieces;
                partition.blocks = static_cast<size_t>(used_blocks) + 1;
                partition.area = static_cast<size_t>(used_area) + target_area_;
                partitions_.push_back(std::move(partition));
            }
            return;
        }

        const placement_shape& shape = shapes_[static_cast<size_t>(shape_index) + 1];
        const int max_count = std::min(
            max_other - used_blocks, (available_area - used_area) / static_cast<int>(shape.area()));
        for (int count = 0; count <= max_count; ++count) {
            counts[static_cast<size_t>(shape_index)] = static_cast<u8>(count);
            generate(shape_index + 1, used_blocks + count,
                     used_area + count * static_cast<int>(shape.area()), layout_index,
                     available_area);
        }
        counts[static_cast<size_t>(shape_index)] = 0;
    };

    for (size_t layout_index = 0; layout_index < layouts_.size(); ++layout_index) {
        const wall_layout& layout = layouts_[layout_index];
        if (layout.target_allowed == 0) {
            continue;
        }
        const int available_area = layout.free_cells - target_area_;
        if (available_area < 0) {
            continue;
        }
        generate(0, 0, 0, layout_index, available_area);
    }
}

auto placement_space::partitions() const -> const std::vector<placement_partition>&
{
    return partitions_;
}

auto placement_space::partitions() -> std::vector<placement_partition>&
{
    return partitions_;
}

auto placement_space::partition(const size_t index) const -> const placement_partition&
{
    return partitions_.at(index);
}

auto placement_space::partition(const size_t index) -> placement_partition&
{
    return partitions_.at(index);
}

auto placement_space::partition_count() const -> size_t
{
    return partitions_.size();
}

auto placement_space::width() const -> int
{
    return width_;
}

auto placement_space::height() const -> int
{
    return height_;
}

auto placement_space::key_bytes(const size_t blocks) const -> size_t
{
    return std::clamp<size_t>((6 * blocks + 7) / 8, 1, MAX_KEY_BYTES);
}

auto placement_space::free_cells(const placement_partition& partition) const -> size_t
{
    return static_cast<size_t>(layouts_[partition.wall_layout].free_cells);
}

auto placement_space::free_cells() const -> size_t
{
    return layouts_.empty() ? 0 : static_cast<size_t>(layouts_.front().free_cells);
}

auto placement_space::fixed_bytes() const -> size_t
{
    size_t bytes = partitions_.size() * sizeof(placement_partition);
    for (const placement_partition& partition : partitions_) {
        bytes += partition.counts.size();
    }
    bytes += shapes_.size() * sizeof(placement_shape);
    bytes += layouts_.size() * sizeof(wall_layout);
    return bytes;
}

auto placement_space::pack_key(const enumeration_state& state, u8* key) const -> void
{
    int total = 0;
    for (const u8 count : state.counts) {
        total += count;
    }
    const int bits = 6 * total;

    if (bits <= 64) {
        u64 word = 0;
        int bit = 0;
        for (size_t shape = 0; shape < shapes_.size(); ++shape) {
            for (u8 i = 0; i < state.counts[shape]; ++i) {
                word |= u64(state.cells[shape][i]) << bit;
                bit += 6;
            }
        }
        std::memcpy(key, &word, static_cast<size_t>((bits + 7) / 8));
        return;
    }

    key_words words;
    int bit = 0;
    for (size_t shape = 0; shape < shapes_.size(); ++shape) {
        for (u8 i = 0; i < state.counts[shape]; ++i) {
            set_cell(words, bit, state.cells[shape][i]);
            bit += 6;
        }
    }
    store_key(words, static_cast<size_t>((bit + 7) / 8), key);
}

auto placement_space::decode_key(const placement_partition& partition, const u8* key,
                                 std::array<std::array<u8, puzzle::MAX_BLOCKS>, MAX_SHAPES>& cells,
                                 std::array<u8, MAX_SHAPES>& counts) const -> void
{
    counts.fill(0);
    int bit = 0;

    if (partition.blocks <= 10) {
        const u64 word = load_le64(key, key_bytes(partition.blocks));
        for (size_t shape = 0; shape < shapes_.size(); ++shape) {
            counts[shape] = shape == 0 ? 1 : partition.counts[shape - 1];
            for (u8 i = 0; i < counts[shape]; ++i) {
                cells[shape][i] = static_cast<u8>((word >> bit) & 0x3f);
                bit += 6;
            }
        }
        return;
    }

    const key_words words = load_key(key, key_bytes(partition.blocks));
    for (size_t shape = 0; shape < shapes_.size(); ++shape) {
        counts[shape] = shape == 0 ? 1 : partition.counts[shape - 1];
        for (u8 i = 0; i < counts[shape]; ++i) {
            cells[shape][i] = get_cell(words, bit);
            bit += 6;
        }
    }
}

auto placement_space::emit_state(const enumeration_state& state, emit_fn emit, void* context) const
    -> void
{
    u8 key[MAX_KEY_BYTES];
    pack_key(state, key);
    emit(context, key, state.cells[0][0] == goal_cell_);
}

auto placement_space::recurse(const placement_partition& partition, const wall_layout& layout,
                              const int pos, const u64 occupied, const int occupied_cells,
                              const int skipped, const int remaining_blocks,
                              const int remaining_area, enumeration_state& state,
                              const std::stop_token& stop, bool& cancelled, const bool pack_keys,
                              emit_fn emit, void* context) const -> void
{
    if (cancelled || ((++state.steps & 0xfff) == 0 && stop.stop_requested())) {
        cancelled = true;
        return;
    }

    int cell = cells_;
    if (pos < cells_) {
        const u64 free_from = (~occupied) >> pos;
        if (free_from != 0) {
            cell = std::min(cells_, pos + std::countr_zero(free_from));
        }
    }

    // Once the last possible target cell has been passed, the target can never
    // be placed anymore.
    if (state.target_cell < 0 && cell > layout.target_last_cell) {
        return;
    }

    const int total_other = static_cast<int>(partition.blocks) - 1;
    if (state.target_cell >= 0 && state.placed_other == total_other) {
        ++state.emitted;
        if (state.cells[0][0] == goal_cell_) {
            state.has_goal = true;
        }
        if (emit != nullptr) {
            if (pack_keys) {
                emit_state(state, emit, context);
            } else {
                emit(context, nullptr, state.cells[0][0] == goal_cell_);
            }
        }
        return;
    }

    if (cell >= cells_) {
        return;
    }

    const int remaining_cells = cells_ - occupied_cells - skipped;
    if (remaining_blocks > remaining_cells || remaining_area > remaining_cells) {
        return;
    }

    // Place the target.
    if (state.target_cell < 0 && ((layout.target_allowed >> cell) & 1u) != 0) {
        const u64 mask = shapes_[0].masks[static_cast<size_t>(cell)];
        if (mask != 0 && (mask & occupied) == 0) {
            state.target_cell = cell;
            state.cells[0][0] = static_cast<u8>(cell);
            state.counts[0] = 1;
            recurse(partition, layout, cell + 1, occupied | mask, occupied_cells + target_area_,
                    skipped, remaining_blocks - 1, remaining_area - target_area_, state, stop,
                    cancelled, pack_keys, emit, context);
            state.counts[0] = 0;
            state.target_cell = -1;
        }
    }

    // Place one of the remaining inventory blocks.
    for (size_t group = 0; group < partition.counts.size(); ++group) {
        if (state.counts[group + 1] >= partition.counts[group]) {
            continue;
        }
        const placement_shape& shape = shapes_[group + 1];
        const u64 mask = shape.masks[static_cast<size_t>(cell)];
        if (mask == 0 || (mask & occupied) != 0) {
            continue;
        }
        const int area = static_cast<int>(shape.area());
        state.cells[group + 1][state.counts[group + 1]] = static_cast<u8>(cell);
        ++state.counts[group + 1];
        ++state.placed_other;
        recurse(partition, layout, cell + 1, occupied | mask, occupied_cells + area, skipped,
                remaining_blocks - 1, remaining_area - area, state, stop, cancelled, pack_keys,
                emit, context);
        --state.placed_other;
        --state.counts[group + 1];
    }

    // Leave this cell empty and continue with the next one.
    recurse(partition, layout, cell + 1, occupied, occupied_cells, skipped + 1, remaining_blocks,
            remaining_area, state, stop, cancelled, pack_keys, emit, context);
}

auto placement_space::enumerate(const size_t index, const std::stop_token stop, emit_fn emit,
                                void* context, bool& cancelled, const bool pack_keys) const
    -> size_t
{
    const placement_partition& partition = partitions_.at(index);
    if (partition.blocks == 0) {
        return 0;
    }

    const wall_layout& layout = layouts_.at(partition.wall_layout);
    enumeration_state state;
    state.target_cell = -1;
    recurse(partition, layout, 0, layout.mask, layout.wall_cells, 0,
            static_cast<int>(partition.blocks), static_cast<int>(partition.area), state, stop,
            cancelled, pack_keys, emit, context);
    return state.emitted;
}

auto placement_space::count(const size_t index, const std::stop_token stop, bool& cancelled) const
    -> std::pair<size_t, bool>
{
    const placement_partition& partition = partitions_.at(index);
    if (partition.blocks == 0) {
        return {0, false};
    }

    const wall_layout& layout = layouts_.at(partition.wall_layout);
    enumeration_state state;
    state.target_cell = -1;
    recurse(partition, layout, 0, layout.mask, layout.wall_cells, 0,
            static_cast<int>(partition.blocks), static_cast<int>(partition.area), state, stop,
            cancelled, false, nullptr, nullptr);
    return {state.emitted, state.has_goal};
}

auto placement_space::for_each_move(const placement_partition& partition, const u8* key,
                                    move_fn callback, void* context) const -> void
{
    for_each_move(partition, key, [&](const u8* moved) { callback(context, moved); });
}

auto placement_space::is_goal(const u8* key) const -> bool
{
    return static_cast<int>(key[0] & 0x3f) == goal_cell_;
}

auto placement_space::decode_blocks(const placement_partition& partition, const u8* key) const
    -> std::array<u16, puzzle::MAX_BLOCKS>
{
    std::array<std::array<u8, puzzle::MAX_BLOCKS>, MAX_SHAPES> cells{};
    std::array<u8, MAX_SHAPES> counts{};
    decode_key(partition, key, cells, counts);

    std::array<u16, puzzle::MAX_BLOCKS> blocks{};
    blocks.fill(0x8000);
    size_t index = 0;
    for (size_t shape = 0; shape < shapes_.size(); ++shape) {
        const placement_shape& block_shape = shapes_[shape];
        for (u8 i = 0; i < counts[shape]; ++i) {
            const int cell = cells[shape][i];
            const int x = cell % width_;
            const int y = cell / width_;
            blocks[index++] =
                static_cast<u16>((shape == 0 ? 2 : 0) | ((block_shape.width - 1) << 2) |
                                 ((block_shape.height - 1) << 5) | (x << 8) | (y << 11));
        }
    }
    return blocks;
}

auto placement_space::to_puzzle(const placement_partition& partition, const u8* key) const -> puzzle
{
    const std::array<u16, puzzle::MAX_BLOCKS> blocks = decode_blocks(partition, key);
    return puzzle(static_cast<u8>(width_), static_cast<u8>(height_), static_cast<u8>(goal_x_),
                  static_cast<u8>(goal_y_), restricted_, true, blocks,
                  layouts_.at(partition.wall_layout).mask);
}

auto placement_space::state_repr(const placement_partition& partition, const u8* key) const
    -> std::array<u64, 4>
{
    std::array<u16, puzzle::MAX_BLOCKS> blocks = decode_blocks(partition, key);
    std::sort(blocks.begin(), blocks.begin() + static_cast<std::ptrdiff_t>(partition.blocks));

    const u16 meta = static_cast<u16>(((width_ - 1) << 7) | ((height_ - 1) << 10) | (goal_x_ << 1) |
                                      (goal_y_ << 4) | (restricted_ ? 1 : 0) | (1 << 13));

    std::array<u64, 4> raw{};
    raw[0] = u64(meta) | (u64(blocks[0]) << 16) | (u64(blocks[1]) << 32) | (u64(blocks[2]) << 48);
    raw[1] =
        u64(blocks[3]) | (u64(blocks[4]) << 16) | (u64(blocks[5]) << 32) | (u64(blocks[6]) << 48);
    raw[2] =
        u64(blocks[7]) | (u64(blocks[8]) << 16) | (u64(blocks[9]) << 32) | (u64(blocks[10]) << 48);
    raw[3] = u64(blocks[11]) | (u64(blocks[12]) << 16) | (u64(blocks[13]) << 32) |
        (u64(blocks[14]) << 48);
    return raw;
}

auto placement_repr_less(const std::array<u64, 4>& a, const std::array<u64, 4>& b) -> bool
{
    return repr_less(a, b);
}
