#pragma once

#include "amaneq.hpp"
#include "calib.hpp"
#include "event.hpp"
#include "record_reader.hpp"

#include <array>
#include <bitset>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gr {

// Signed 24-bit modular difference (a - b) in [-2^23, 2^23 - 1], handling 0xffffff -> 0x000000 wrap.
inline constexpr std::int32_t hb_delta_24(std::uint32_t a, std::uint32_t b) noexcept {
    const std::uint32_t diff = (a - b + (1u << 23)) & 0xffffffu;
    return static_cast<std::int32_t>(diff) - static_cast<std::int32_t>(1u << 23);
}

struct ObservedFemInfo {
    std::uint64_t leading_hits{0};
    std::uint64_t trailing_hits{0};
    std::optional<std::uint16_t> first_leading_channel{};
};

struct TriggerAssociationSummary {
    std::uint64_t reversed_hbf{0};
    std::uint64_t duplicate_hbf{0};
    std::uint64_t missing_hbf{0};
    std::uint64_t late_hbf{0};
    std::uint64_t empty_meta_records{0};
    std::uint64_t meta_frames{0};
    std::uint64_t slice_frames{0};
    std::uint64_t full_timeframes{0};
    std::uint64_t standalone_stf_frames{0};
    std::uint64_t v0_frames{0};
    std::uint64_t total_hbf_frames{0};
    std::uint64_t raw_leading_words{0};
    std::uint64_t raw_trailing_words{0};
    std::uint64_t raw_throttling_words{0};
    std::uint64_t full_events{0};
    std::uint64_t trigger_words{0};
    std::uint64_t unmatched_meta_groups{0};
    std::uint64_t unmatched_trigger_words{0};
    std::uint64_t checked_data_words{0};
    std::uint64_t matched_empty_slices{0};
    std::uint64_t matched_multi_trigger_slices{0};
    std::uint64_t multi_trigger_slices_also_fitting_another_window{0};
    std::uint64_t nonempty_multi_trigger_slices_also_fitting_another_window{0};
    std::uint64_t empty_after_earlier_window_underflow{0};
    std::uint64_t empty_start_crossings{0};
    std::uint64_t empty_end_crossings{0};
    std::optional<std::int64_t> min_hit_minus_trigger_4ns{};
    std::optional<std::int64_t> max_hit_minus_trigger_4ns{};
    std::array<std::uint64_t, kTriggerStatusCount> status_counts{};
    std::map<std::uint32_t, std::uint64_t> trigger_words_by_raw_type;
    std::map<std::uint8_t, std::uint64_t> trigger_window_flag_counts;
    std::map<std::size_t, std::uint64_t> meta_by_trigger_count;
    std::map<std::uint32_t, ObservedFemInfo> observed_fems;

    std::uint64_t status_count(TriggerMatchStatus s) const noexcept {
        const auto idx = static_cast<std::size_t>(s);
        return (idx < status_counts.size()) ? status_counts[idx] : 0;
    }

    bool has_any_status_counts() const noexcept {
        for (std::uint64_t c : status_counts) {
            if (c != 0) return true;
        }
        return false;
    }
};

struct EventBuilderOptions {
    int before_ticks_4ns{125};
    int after_ticks_4ns{125};
    ReaderOptions reader{};
    const DetectorCalib* calib{nullptr};
    std::optional<FullHardwareTrigger> full_hw_trigger{};
    bool hbf_order{false};
    bool warn_hbf{true};
    bool full_hbf{false};
};

class EventBuilder {
public:
    explicit EventBuilder(EventBuilderOptions opts = {});

    void reset();
    void feed_bytes(ByteSpan chunk, EventBatch& out);
    void accept_record(const RecordView& rec, EventBatch& out);
    void finish(EventBatch& out);

    const TriggerAssociationSummary& summary() const noexcept {
        for (const auto& e : raw_type_cache_) {
            if (e.used) summary_.trigger_words_by_raw_type[e.type] = e.count;
        }
        for (auto& kv : summary_.trigger_window_flag_counts) kv.second = window_counts_[kv.first];
        for (auto& kv : summary_.meta_by_trigger_count) {
            if (kv.first < trigger_counts_.size()) kv.second = trigger_counts_[kv.first];
        }
        return summary_;
    }
    std::uint64_t total_emitted_events() const noexcept { return emitted_events_; }
    std::uint64_t current_run() const noexcept { return current_run_; }
    std::uint64_t current_start_unixtime() const noexcept { return current_start_unixtime_; }
    const std::string& current_run_comment() const noexcept { return current_run_comment_; }

private:
    struct ParsedBoard {
        std::uint32_t fem_id{0};
        std::uint16_t fem_type{0};
        std::uint64_t delim1{0};
        std::uint64_t delim2{0};
        std::uint32_t hb_id{0};
        std::uint16_t hb_flags{0};
        std::vector<RawHit> hits;
    };

    struct ParsedSliceOrMeta {
        std::uint64_t seq{0};
        std::uint64_t file_offset{0};
        std::uint32_t tf_id{0};
        std::uint16_t tf_type{0};
        bool is_meta{false};
        bool flagged{false};
        bool hb_issue{false};
        std::uint32_t filter_blocks{0};
        std::uint32_t trigger_lists{0};
        std::vector<std::pair<std::uint32_t, std::uint32_t>> triggers;
        std::vector<ParsedBoard> boards;
        std::uint64_t word_count{0};
        std::optional<std::int64_t> earliest_4ns{};
        std::optional<std::int64_t> latest_4ns{};

        const ParsedBoard* find_board(std::uint32_t fid, std::size_t hint_idx = 0) const noexcept {
            if (hint_idx < boards.size() && boards[hint_idx].fem_id == fid) {
                return &boards[hint_idx];
            }
            for (const auto& b : boards) {
                if (b.fem_id == fid) return &b;
            }
            return nullptr;
        }

        std::optional<std::uint32_t> consensus_heartbeat() const;
        bool within_window(std::int64_t trg_4ns, int before, int after) const noexcept;
    };

    struct FullHbfBucket {
        std::uint32_t hb_id{0};
        std::uint64_t frame_seq{0};
        std::uint64_t file_offset{0};
        std::uint32_t tf_id{0};
        std::uint16_t tf_type{0};
        std::vector<std::pair<std::uint32_t, std::uint32_t>> filter_triggers;
        std::vector<ParsedBoard> boards;

        const ParsedBoard* find_board(std::uint32_t fid, std::size_t hint_idx = 0) const noexcept {
            if (hint_idx < boards.size() && boards[hint_idx].fem_id == fid) {
                return &boards[hint_idx];
            }
            for (const auto& b : boards) {
                if (b.fem_id == fid) return &b;
            }
            return nullptr;
        }
    };

    struct HbfGroup {
        std::optional<ParsedSliceOrMeta> meta;
        std::vector<ParsedSliceOrMeta> slices;
        std::optional<FullHbfBucket> full;
        std::size_t bytes{0};
    };

    static constexpr std::int64_t kHistory = 4096;
    std::bitset<kHistory> seen_{};
    std::int64_t low_{0}, high_{0}, last_{0};
    bool started_{false}, locked_{false};
    bool warned_missing_{false}, warned_duplicate_{false}, warned_reverse_{false};
    std::optional<std::int64_t> next_;
    std::vector<std::optional<HbfGroup>> queue_;
    std::size_t queued_{0};
    std::size_t queued_bytes_{0};

    void note_missing(std::uint64_t n);
    void expire_before(std::int64_t bound);
    void accept_group(std::uint32_t hb, HbfGroup&& group, EventBatch& out);
    void emit_meta_group(HbfGroup& group, EventBatch& out);
    void emit_group(HbfGroup& group, EventBatch& out);
    void drain_groups(EventBatch& out, bool finish);
    void flush_full(EventBatch& out);
    void finish_segment(EventBatch& out);

    ParsedBoard acquire_board();
    ParsedSliceOrMeta acquire_frame();
    void recycle_frame(ParsedSliceOrMeta&& f);
    void recycle_full_bucket(FullHbfBucket&& b);
    ObservedFemInfo& get_fem_stat(std::uint32_t fem_id);
    void add_raw_trigger_type(std::uint32_t typ) noexcept;

    ParsedSliceOrMeta parse_meta_or_slice(const RecordView& rec);
    void commit_meta_group(EventBatch& out);
    void process_full_tf(const RecordView& rec, EventBatch& out);
    void process_legacy_or_standalone(const RecordView& rec);
    void account_raw_word_tag(ObservedFemInfo& fstat,
                              std::uint8_t tag,
                              std::uint16_t fem_type,
                              std::uint16_t channel = 0) noexcept;
    void emit_full_hbf(const FullHbfBucket* prev,
                       const FullHbfBucket& curr,
                       const FullHbfBucket* next,
                       EventBatch& out);

    EventBuilderOptions opts_;
    TopLevelStreamReader stream_reader_;
    std::uint64_t current_run_{0};
    std::uint64_t current_start_unixtime_{0};
    std::string current_run_comment_{};
    std::uint64_t tf_seq_{0};
    std::uint64_t emitted_events_{0};

    std::optional<ParsedSliceOrMeta> pending_meta_;
    std::vector<ParsedSliceOrMeta> pending_slices_;
    std::vector<ParsedBoard> board_pool_;
    std::vector<ParsedSliceOrMeta> frame_pool_;
    std::vector<std::pair<std::uint32_t, ObservedFemInfo*>> fem_stats_cache_;
    std::vector<std::uint32_t> seen_fems_;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> tf_triggers_;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> emit_triggers_;

    std::optional<FullHbfBucket> full_prev_;
    std::optional<FullHbfBucket> full_curr_;

    struct RawTypeCacheEntry {
        std::uint32_t type{0};
        std::uint64_t count{0};
        bool used{false};
    };
    mutable TriggerAssociationSummary summary_{};
    std::array<RawTypeCacheEntry, 4> raw_type_cache_{};
    std::array<std::uint64_t, 256> window_counts_{};
    std::array<std::uint64_t, 16> trigger_counts_{};
};

EventBatch build_events_from_file(const std::filesystem::path& path,
                                  EventBuilderOptions opts = {},
                                  std::size_t chunk_bytes = 1024 * 1024);

} // namespace gr
