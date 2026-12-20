#pragma once

#include "calib.hpp"
#include "event.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace gr {

// Output-only Tamii BLD1+MT Ver 4.0 exporter (ROOT-independent).
// Reference plastic timing offset inside the 19-bit V1190 window [0, 524287] (100 ps ticks, 2.0 us).
// Large enough that kWsanaRefTick + llround((dt_ns + bld_vdc_offset_ns) * 10.0) does not underflow.
inline constexpr std::int64_t kWsanaRefTick = 20000;

struct BldExportOptions {
    bool allow_overwrite{false};
    bool synthesize_trailing_from_tot{true};
    bool fail_on_missing_reference{false};
    bool append_block_end_event{false};
    std::uint16_t events_per_block{128};
    std::uint32_t run_unixtime{0u};            // 0 = inherit source FileSink / provenance start_unixtime
    std::string run_comment{};                 // empty = inherit source FileSink / provenance run_comment
    std::filesystem::path source_input_path{}; // optional: checked via verify_output_path_safety
};

struct BldConversionReport {
    std::uint64_t run_number{0};
    std::uint32_t run_unixtime{0};
    std::uint64_t input_events{0};
    std::uint64_t exported_events{0};
    std::uint64_t blocks_written{0}; // data blocks (excluding Block 0 RunComment)
    std::uint64_t v1190_leading_words{0};
    std::uint64_t synthesized_trailing_words{0};
    std::uint64_t clamped_tdc_overflows{0};
    std::uint64_t unmapped_raw_hits{0};
    std::uint64_t unmapped_vdc_wires{0};
    std::uint64_t missing_reference_events{0};
};

// Inverse wsana GR VDC V1190 channel map:
// (plane 0..3, 0-based wire) -> {geo 0..7, ch 0..111}, or {-1, -1} if out of range.
std::pair<int, int> wsana_gr_inverse_vdc(int plane, int wire_0based) noexcept;

// O(1)-RAM streaming Tamii BLD1+MT Ver 4.0 writer (RunComment + FIELD_PLA + FIELD_GV_NEW).
// Applies `calib.bld_vdc_offset_ns` to VDC hits.
// When `!found_pl_ref`, emits only FIELD_PLA reference words (ch 15, ch 31 = kWsanaRefTick)
// to preserve 1-to-1 event numbering with wsana without 19-bit saturation or fake coincidences.
class Bld1StreamWriter {
public:
    Bld1StreamWriter(const std::filesystem::path& output_bld_path,
                     const DetectorCalib& calib,
                     const BldExportOptions& opts = {},
                     std::uint64_t initial_run = 0);
    ~Bld1StreamWriter();

    Bld1StreamWriter(const Bld1StreamWriter&) = delete;
    Bld1StreamWriter& operator=(const Bld1StreamWriter&) = delete;

    void set_run_metadata(std::uint64_t run,
                          std::uint64_t start_unixtime,
                          const std::string& run_comment = {}) noexcept;
    void write_batch(const EventBatch& batch);
    BldConversionReport finalize();

private:
    std::filesystem::path out_path_;
    const DetectorCalib& calib_;
    BldExportOptions opts_;
    std::shared_ptr<void> staging_{};
    std::shared_ptr<void> impl_{};
    std::vector<char> io_buf_;
    std::ofstream out_;
    std::uint32_t pending_unixtime_{0};
    std::string pending_comment_{};
    bool run_header_written_{false};
    bool finalized_{false};
    std::uint32_t bld_seq_{0};
    BldConversionReport rep_{};
};

// Convenience single-batch exporter to Tamii BLD1+MT Ver 4.0.
BldConversionReport export_batch_to_bld1(const EventBatch& batch,
                                         const DetectorCalib& calib,
                                         const std::filesystem::path& output_bld_path,
                                         const BldExportOptions& opts = {});

} // namespace gr
