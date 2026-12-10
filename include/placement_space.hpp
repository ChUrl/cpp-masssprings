#ifndef PLACEMENT_SPACE_HPP_
#define PLACEMENT_SPACE_HPP_

#include "puzzle_space.hpp"
#include "wall_layout.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

namespace placement_detail
{
inline auto load_le64(const u8* key, const size_t bytes) -> u64
{
    if (bytes >= 4) {
        u32 lo = 0;
        u32 hi = 0;
        std::memcpy(&lo, key, 4);
        std::memcpy(&hi, key + bytes - 4, 4);
        return static_cast<u64>(lo) | (static_cast<u64>(hi) << ((bytes - 4) * 8));
    }
    if (bytes >= 2) {
        u16 lo = 0;
        std::memcpy(&lo, key, 2);
        return static_cast<u64>(lo) | (static_cast<u64>(key[bytes - 1]) << ((bytes - 1) * 8));
    }
    return key[0];
}

inline auto mix64(u64 value) -> u64
{
    value += 0x9e3779b97f4a7c15ull;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ull;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebull;
    return value ^ (value >> 31);
}
} // namespace placement_detail

/**
 * The legal moves of one shape anchored at one cell. `count` is constant for a
 * given (shape, cell), so the loop over `target` has a stable trip count and needs
 * no "is this direction legal" test.
 */
struct placement_moves
{
    u8 count = 0;
    std::array<std::int8_t, 4> target{};
};

/**
 * One block shape in a puzzle-space partition. The target is always shape 0.
 * masks[cell] is the board coverage bitmap of the shape anchored at cell, or 0
 * if the shape does not fit there. moves[cell] lists the anchor cells the shape
 * reaches when it moves one cell, precomputed with the board bounds and the
 * movement rules. The tables are per shape and independent of the partition, so a
 * move needs no division and no bounds switch.
 */
struct placement_shape
{
    block shape;
    u8 width = 1;
    u8 height = 1;
    bool target = false;
    u8 dirs = 0;
    std::array<u64, 64> masks{};
    std::array<placement_moves, 64> moves{};

    [[nodiscard]] auto area() const -> size_t
    {
        return static_cast<size_t>(width) * height;
    }
};

/**
 * An exact block multiset: the target plus counts[i] copies of inventory shape i.
 * A move never changes the multiset, so components never cross partitions.
 */
struct placement_partition
{
    std::vector<u8> counts;
    u32 wall_layout = 0;
    size_t wall_pieces = 0;
    size_t blocks = 0; // including the target
    size_t area = 0;   // including the target
    size_t placements = 0;
    bool has_goal = false;
};

/**
 * Dense state table with a CHD-style minimal perfect hash index.
 *
 * Keys are stored densely (id = insertion order). build_index() constructs the
 * MPHF once; after that find()/lookup() map a key to its dense id without a
 * separate slot array. lookup() is unchecked and is used by the search where
 * every generated neighbour is guaranteed to be a member of the key set.
 *
 * The displacement is multiplied by a second, independent hash of the key, so
 * two keys that share the hash bits used for the bucket can still be separated.
 */
class placement_table
{
public:
    // Reports the progress of the current construction step. done/total is the
    // finished fraction of the step; the index build reports permille (total is
    // 1000), so callers can show one continuous bar for the whole build.
    using index_progress_fn = void (*)(void* context, size_t done, size_t total);

    placement_table(size_t expected, size_t bytes);

    // Appends a key that is not present yet and returns its dense id.
    auto insert(const u8* key) -> u32;

    /**
     * Builds the minimal perfect hash. Must be called after all inserts and
     * before find()/lookup(). ids_to_remap is updated from insertion ids to the
     * new dense ids (used for the goal states collected during enumeration).
     *
     * Construction can take seconds for large partitions, so it polls stop and
     * returns false when the search was cancelled (the index is left unbuilt
     * then) or when no displacement table could be found. report (optional) is
     * called periodically with the stage progress.
     */
    auto build_index(std::vector<u32>* ids_to_remap = nullptr, std::stop_token stop = {},
                     index_progress_fn report = nullptr, void* context = nullptr,
                     threadpool pool = std::nullopt) -> bool;

    [[nodiscard]] auto find(const u8* key) const -> std::optional<u32>;
    [[nodiscard]] inline auto lookup(const u8* key) const -> u32;
    [[nodiscard]] inline auto key(u32 id) const -> const u8*;
    [[nodiscard]] auto size() const -> size_t;
    [[nodiscard]] auto bytes() const -> size_t;
    [[nodiscard]] auto index_built() const -> bool;

private:
    struct shard
    {
        u32 base_id = 0;
        u32 count = 0;
        u32 bucket_mask = 0;
        u32 slot_mask = 0;
        u64 slot_seed = 0xbf58476d1ce4e5b9ull;
        std::vector<u32> displacements;
        std::vector<u64> occupied;
        std::vector<u32> rank_prefix;
    };

    size_t bytes_ = 1;
    size_t size_ = 0;
    std::vector<u8> keys_;
    std::vector<shard> shards_;
    size_t shard_mask_ = 0;
    u64 master_seed_ = 0x9e3779b97f4a7c15ull;
    bool built_ = false;

    [[nodiscard]] inline auto hash_key(const u8* key, u64 seed) const -> u64;
    [[nodiscard]] auto build_shard(shard& s, const u8* src_keys, u8* dst_keys, size_t shard_count,
                                   const std::stop_token& stop, index_progress_fn report = nullptr,
                                   void* context = nullptr) const -> bool;
    [[nodiscard]] auto key_equal(const u8* a, const u8* b) const -> bool;
};

inline auto placement_table::hash_key(const u8* key, const u64 seed) const -> u64
{
    if (bytes_ <= 8) {
        return placement_detail::mix64(placement_detail::load_le64(key, bytes_) ^ seed);
    }

    const u64 low = placement_detail::load_le64(key, 8);
    const u64 high = placement_detail::load_le64(key + 8, bytes_ - 8);
    return placement_detail::mix64(low ^ placement_detail::mix64(high + seed));
}

inline auto placement_table::lookup(const u8* key) const -> u32
{
    const u64 h0 = hash_key(key, master_seed_);
    const shard& s = shards_[(h0 >> 58) & shard_mask_];
    const size_t bucket = h0 & s.bucket_mask;
    const u64 pos = ((h0 >> 20) + s.displacements[bucket] * hash_key(key, s.slot_seed)) &
        s.slot_mask;
    const size_t word = pos >> 6;
    const size_t bit = pos & 63;
    return s.base_id + s.rank_prefix[word] +
        static_cast<u32>(std::popcount(s.occupied[word] & ((u64(1) << bit) - 1)));
}

inline auto placement_table::key(const u32 id) const -> const u8*
{
    return keys_.data() + static_cast<size_t>(id) * bytes_;
}

/**
 * Exact-multiset placement space for one puzzle-space configuration.
 *
 * States are encoded as a sequence of 6-bit board cells: the target cell first,
 * then the cells of every inventory shape group in ascending order. Because the
 * partition fixes the shape multiset, the shape ids need not be stored.
 */
class placement_space
{
public:
    using emit_fn = void (*)(void* context, const u8* key, bool goal);
    using move_fn = void (*)(void* context, const u8* key);

    explicit placement_space(const puzzle_space_config& config, std::stop_token stop = {});

    [[nodiscard]] auto layouts() const -> const std::vector<wall_layout>&;
    [[nodiscard]] auto wall_layout_count() const -> size_t;
    [[nodiscard]] auto error() const -> const std::string&;

    [[nodiscard]] auto partitions() const -> const std::vector<placement_partition>&;
    auto partitions() -> std::vector<placement_partition>&;
    [[nodiscard]] auto partition(size_t index) const -> const placement_partition&;
    auto partition(size_t index) -> placement_partition&;
    [[nodiscard]] auto partition_count() const -> size_t;
    [[nodiscard]] auto width() const -> int;
    [[nodiscard]] auto height() const -> int;
    [[nodiscard]] auto key_bytes(size_t blocks) const -> size_t;
    [[nodiscard]] auto fixed_bytes() const -> size_t;
    // Cells that are not walls for a specific partition. A partition whose area
    // equals this fills the whole board, so no move is possible at all.
    [[nodiscard]] auto free_cells(const placement_partition& partition) const -> size_t;
    // Compatibility accessor for single-layout users/tests.
    [[nodiscard]] auto free_cells() const -> size_t;

    /**
     * Counts the placements of one partition and reports whether any of them
     * puts the target on the goal cell. touched is set when the stop token was
     * observed.
     */
    auto count(size_t index, std::stop_token stop, bool& cancelled) const
        -> std::pair<size_t, bool>;

    /**
     * Enumerates every placement of one partition exactly once. Returns the
     * number of emitted states (which equals count(index, ...) unless the search
     * was cancelled). With pack_keys == false the key passed to emit is null:
     * callers that only count placements (and check the goal flag) do not have to
     * pay for packing it.
     */
    auto enumerate(size_t index, std::stop_token stop, emit_fn emit, void* context, bool& cancelled,
                   bool pack_keys = true) const -> size_t;

    /**
     * Calls callback for every legal move of a state. Every generated key is a
     * member of the same partition (the placement set is closed under moves).
     */
    template <typename Callback>
    auto for_each_move(const placement_partition& partition, const u8* key,
                       Callback&& callback) const -> void;

    auto for_each_move(const placement_partition& partition, const u8* key, move_fn callback,
                       void* context) const -> void;

    [[nodiscard]] auto is_goal(const u8* key) const -> bool;

    // Converts a state into the canonical puzzle representation.
    [[nodiscard]] auto to_puzzle(const placement_partition& partition, const u8* key) const
        -> puzzle;

    // The exact 32-byte puzzle ordering words (repr.raw[0..3]).
    [[nodiscard]] auto state_repr(const placement_partition& partition, const u8* key) const
        -> std::array<u64, 4>;

private:
    static constexpr size_t MAX_SHAPES = 16;
    static constexpr size_t MAX_KEY_BYTES = 16;

    struct enumeration_state
    {
        std::array<std::array<u8, puzzle::MAX_BLOCKS>, MAX_SHAPES> cells{};
        std::array<u8, MAX_SHAPES> counts{};
        int target_cell = -1;
        int placed_other = 0;
        size_t steps = 0;
        size_t emitted = 0;
        bool has_goal = false;
    };

    std::vector<placement_shape> shapes_;
    std::vector<placement_partition> partitions_;
    std::vector<wall_layout> layouts_;

    int width_ = 0;
    int height_ = 0;
    int cells_ = 0;
    bool restricted_ = false;
    int goal_x_ = 0;
    int goal_y_ = 0;
    int goal_cell_ = 0;
    int target_area_ = 0;
    u64 target_range_mask_ = 0;
    std::string error_;

    [[nodiscard]] auto shape_dirs(const block& b) const -> u8;
    auto build_masks() -> void;
    auto build_partitions(const puzzle_space_config& config) -> void;
    auto pack_key(const enumeration_state& state, u8* key) const -> void;
    auto decode_key(const placement_partition& partition, const u8* key,
                    std::array<std::array<u8, puzzle::MAX_BLOCKS>, MAX_SHAPES>& cells,
                    std::array<u8, MAX_SHAPES>& counts) const -> void;
    auto decode_blocks(const placement_partition& partition, const u8* key) const
        -> std::array<u16, puzzle::MAX_BLOCKS>;
    auto recurse(const placement_partition& partition, const wall_layout& layout, int pos,
                 u64 occupied, int occupied_cells, int skipped, int remaining_blocks,
                 int remaining_area, enumeration_state& state, const std::stop_token& stop,
                 bool& cancelled, bool pack_keys, emit_fn emit, void* context) const -> void;
    auto emit_state(const enumeration_state& state, emit_fn emit, void* context) const -> void;
};

template <typename Callback>
auto placement_space::for_each_move(const placement_partition& partition, const u8* key,
                                    Callback&& callback) const -> void
{
    const size_t bytes = key_bytes(partition.blocks);
    const bool is_wide = bytes > 8;
    const u64 word = is_wide ? 0 : placement_detail::load_le64(key, bytes);
    unsigned __int128 wide = 0;
    if (is_wide) {
        const u64 lo = placement_detail::load_le64(key, 8);
        const u64 hi = placement_detail::load_le64(key + 8, bytes - 8);
        wide = (static_cast<unsigned __int128>(hi) << 64) | lo;
    }

    // Unpack the partition's cells (<= 15) and build the occupancy bitmap in one pass.
    std::array<u8, puzzle::MAX_BLOCKS> flat_cells;
    u64 occupied = layouts_[partition.wall_layout].mask;
    size_t total_blocks = 0;
    const size_t num_shapes = shapes_.size();
    for (size_t shape = 0; shape < num_shapes; ++shape) {
        const u8 count = shape == 0 ? 1 : partition.counts[shape - 1];
        if (count == 0) {
            continue;
        }
        const auto& masks = shapes_[shape].masks;
        for (u8 i = 0; i < count; ++i) {
            const size_t bit = 6 * total_blocks;
            const u8 cell = is_wide ? static_cast<u8>((wide >> bit) & 0x3f)
                                    : static_cast<u8>((word >> bit) & 0x3f);
            flat_cells[total_blocks++] = cell;
            occupied |= masks[cell];
        }
    }

    u8 moved_key[MAX_KEY_BYTES];
    std::array<u8, puzzle::MAX_BLOCKS> group;
    size_t block_offset = 0;
    for (size_t shape = 0; shape < num_shapes; ++shape) {
        const u8 count = shape == 0 ? 1 : partition.counts[shape - 1];
        if (count == 0) {
            continue;
        }
        const placement_shape& block_shape = shapes_[shape];
        const size_t off = 6 * block_offset;
        const u8* shape_cells = flat_cells.data() + block_offset;
        block_offset += count;

        for (u8 i = 0; i < count; ++i) {
            const int cell = shape_cells[i];
            const u64 rest = occupied & ~block_shape.masks[static_cast<size_t>(cell)];
            const placement_moves& moves = block_shape.moves[static_cast<size_t>(cell)];

            for (u8 move = 0; move < moves.count; ++move) {
                const int target = moves.target[move];
                if ((block_shape.masks[static_cast<size_t>(target)] & rest) != 0) {
                    continue;
                }

                if (count == 1) {
                    if (!is_wide) {
                        const u64 mask = u64{0x3f} << off;
                        const u64 moved = (word & ~mask) | (static_cast<u64>(target) << off);
                        std::memcpy(moved_key, &moved, sizeof(moved));
                    } else {
                        const unsigned __int128 mask =
                            static_cast<unsigned __int128>(0x3f) << off;
                        const unsigned __int128 moved =
                            (wide & ~mask) | (static_cast<unsigned __int128>(target) << off);
                        const u64 lo = static_cast<u64>(moved);
                        const u64 hi = static_cast<u64>(moved >> 64);
                        std::memcpy(moved_key, &lo, 8);
                        std::memcpy(moved_key + 8, &hi, bytes - 8);
                    }
                    callback(moved_key);
                    continue;
                }

                // Copy the sorted group and bubble the single changed cell into place.
                for (u8 k = 0; k < count; ++k) {
                    group[k] = shape_cells[k];
                }
                u8 pos = i;
                const u8 target_u8 = static_cast<u8>(target);
                if (target_u8 > group[pos]) {
                    while (pos + 1 < count && group[pos + 1] < target_u8) {
                        group[pos] = group[pos + 1];
                        ++pos;
                    }
                } else {
                    while (pos > 0 && group[pos - 1] > target_u8) {
                        group[pos] = group[pos - 1];
                        --pos;
                    }
                }
                group[pos] = target_u8;

                if (!is_wide) {
                    u64 group_bits = 0;
                    for (u8 k = 0; k < count; ++k) {
                        group_bits |= static_cast<u64>(group[k]) << (6 * k);
                    }
                    const u64 mask = ((u64{1} << (6 * count)) - 1) << off;
                    const u64 moved = (word & ~mask) | (group_bits << off);
                    std::memcpy(moved_key, &moved, sizeof(moved));
                } else {
                    unsigned __int128 group_bits = 0;
                    for (u8 k = 0; k < count; ++k) {
                        group_bits |= static_cast<unsigned __int128>(group[k]) << (6 * k);
                    }
                    const unsigned __int128 mask =
                        ((static_cast<unsigned __int128>(1) << (6 * count)) - 1) << off;
                    const unsigned __int128 moved = (wide & ~mask) | (group_bits << off);
                    const u64 lo = static_cast<u64>(moved);
                    const u64 hi = static_cast<u64>(moved >> 64);
                    std::memcpy(moved_key, &lo, 8);
                    std::memcpy(moved_key + 8, &hi, bytes - 8);
                }
                callback(moved_key);
            }
        }
    }
}

// Compares two state_repr() results with the exact puzzle::operator< ordering.
[[nodiscard]] auto placement_repr_less(const std::array<u64, 4>& a, const std::array<u64, 4>& b)
    -> bool;

#endif
