#pragma once

#include "calib.hpp"
#include "event.hpp"
#include "event_builder.hpp"
#include "record_reader.hpp"
#include "span.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace gr {

// ============================================================================
// Input Protection & Atomic Temporary File Staging
// ============================================================================

void verify_output_path_safety(const std::filesystem::path& output_path,
                               const std::filesystem::path& input_path = {},
                               bool allow_overwrite = false);

class AtomicOutputFile {
public:
    AtomicOutputFile(const std::filesystem::path& final_path,
                     bool allow_overwrite,
                     const std::filesystem::path& input_path = {});
    ~AtomicOutputFile();

    AtomicOutputFile(const AtomicOutputFile&) = delete;
    AtomicOutputFile& operator=(const AtomicOutputFile&) = delete;

    const std::filesystem::path& final_path() const noexcept { return final_path_; }
    const std::filesystem::path& temp_path() const noexcept { return temp_path_; }
    bool committed() const noexcept { return committed_; }

    void open_ofstream(std::ofstream& out, std::vector<char>& io_buf, std::size_t buf_bytes = 256 * 1024);
    void close_descriptor_keep_temp() noexcept;
    void commit_ofstream(std::ofstream& out);
    void commit();
    void abort() noexcept;

private:
    std::filesystem::path final_path_;
    std::filesystem::path input_path_;
    std::filesystem::path temp_path_;
    bool allow_overwrite_{false};
    int fd_{-1};
    bool temp_exists_{false};
    bool committed_{false};
};

// ============================================================================
// Stream & GRD1 (Revision 3, AMANEQ-only) Integrity Metadata
// ============================================================================

enum class GrdIntegrityStatus : std::uint8_t {
    Intact = 0,
    MissingIndexOnly = 1,
    TruncatedChunkPayload = 2,
    CorruptedChunk = 3,
};

const char* grd_integrity_status_name(GrdIntegrityStatus s) noexcept;

AcquisitionMetadata describe_acquisition(const EventBuilderOptions& opts);

struct ContainerMetadata {
    AcquisitionMetadata acquisition{};
    std::uint64_t run{0};
    std::uint64_t start_unixtime{0};
    std::string run_comment{};
    std::uint64_t original_bytes{0};
    bool index_complete{true};
    bool salvaged{false};
    GrdIntegrityStatus integrity{GrdIntegrityStatus::Intact};
    std::string salvage_reason{};
    bool declared_events_known{false};
    std::uint64_t declared_events{0};
    std::uint64_t recovered_events{0};
    std::uint64_t verified_chunks{0};
    bool is_raw_tap{false};
    bool is_sampled_tap{false};
    std::uint64_t tap_messages{0};
    std::uint64_t tap_parts{0};
    std::uint64_t tap_sequence_gaps{0};
    std::optional<std::uint64_t> truncation_warning_offset{};
};

ContainerMetadata stream_records_auto(const std::filesystem::path& input_path,
                                      const TopLevelStreamReader::Callback& on_record,
                                      ReaderOptions reader_opts = {},
                                      bool allow_truncated_recovery = false);

// ============================================================================
// GRD1 (.grd) — AMANEQ-only Revision 3 Chunked Event Container (split3 + Zstd-3)
// ============================================================================

namespace grd_flag {
inline constexpr std::uint8_t kNone = 0;
inline constexpr std::uint8_t kFullTimeFrameSliced = 1u << 0;
inline constexpr std::uint8_t kSampledOnlineTap = 1u << 1;
} // namespace grd_flag

struct GrdChunkIndexEntry {
    std::uint64_t chunk_file_offset{0};
    std::uint32_t uncompressed_bytes{0};
    std::uint32_t compressed_bytes{0};
    std::uint32_t crc32{0};
    std::uint32_t event_count{0};
    std::uint64_t first_event_index{0};
    std::uint32_t first_hbf_id{0};
    std::uint32_t last_hbf_id{0};
};

struct GrdMetadata {
    AcquisitionMetadata acquisition{};
    std::uint16_t format_version{3};
    std::uint8_t flags{grd_flag::kNone};
    int compression_level{3};
    std::uint64_t file_bytes{0};
    std::uint64_t run{0};
    std::uint64_t start_unixtime{0};
    std::uint64_t total_events{0};
    std::uint64_t total_items{0};
    bool declared_counts_known{true};
    std::uint64_t declared_events{0};
    std::uint64_t declared_items{0};
    std::uint64_t recovered_events{0};
    std::uint64_t recovered_items{0};
    std::uint64_t verified_chunks{0};
    std::uint64_t total_meta_frames{0};
    std::uint64_t dropped_empty_meta_frames{0};
    std::uint64_t slice_frames{0};
    std::uint64_t full_timeframes{0};
    std::uint64_t total_hbf_frames{0};
    std::uint64_t total_throttling_words{0};
    std::uint64_t raw_leading_words{0};
    std::uint64_t raw_trailing_words{0};
    bool has_hbf_range{false};
    std::uint32_t min_hbf_id{0};
    std::uint32_t max_hbf_id{0};
    std::uint32_t declared_min_hbf_id{0};
    std::uint32_t declared_max_hbf_id{0};
    std::string run_comment{};
    bool index_complete{true};
    GrdIntegrityStatus integrity{GrdIntegrityStatus::Intact};
    std::string salvage_reason{};
    std::optional<std::uint64_t> first_unreadable_offset{};
    std::vector<GrdChunkIndexEntry> chunks;
    TriggerAssociationSummary trigger_summary{};
};

struct GrdWriteOptions {
    std::size_t events_per_chunk{2048};
    bool allow_overwrite{false};
    std::optional<std::uint32_t> filter_hbf_id{};
};

// Streaming AMANEQ-only GRD1 rev3 writer with atomic staging commit.
class GrdWriter {
public:
    GrdWriter(const std::filesystem::path& output_grd_path,
              GrdWriteOptions opts = {},
              const std::filesystem::path& source_input_path = {});
    ~GrdWriter();

    GrdWriter(const GrdWriter&) = delete;
    GrdWriter& operator=(const GrdWriter&) = delete;

    void set_run_metadata(std::uint64_t run,
                          std::uint64_t start_unixtime,
                          const std::string& run_comment = {});
    void set_acquisition(const AcquisitionMetadata& acq);
    void set_trigger_summary(const TriggerAssociationSummary& sum);
    void set_flags(std::uint8_t flags) noexcept;

    void write_batch(const EventBatch& batch);
    GrdMetadata finalize();

private:
    std::shared_ptr<void> impl_{};
};

// Per calling thread (1..8 when compiled with threads; header-only defaults to 1).
void set_grd_jobs(unsigned jobs);
unsigned get_grd_jobs() noexcept;

bool is_grd_file(const std::filesystem::path& path);

GrdMetadata inspect_grd_file(const std::filesystem::path& grd_path,
                             bool allow_truncated_recovery = false);

GrdMetadata verify_grd_file(const std::filesystem::path& path);

GrdMetadata write_grd_from_nestdaq(const std::filesystem::path& input_dat_or_grraw,
                                   const std::filesystem::path& output_grd_path,
                                   EventBuilderOptions builder_opts = {},
                                   GrdWriteOptions write_opts = {});

GrdMetadata extract_grd_by_hbf(const std::filesystem::path& input_grd_path,
                               const std::filesystem::path& output_grd_path,
                               std::uint32_t target_hbf_id,
                               bool allow_overwrite = false);

GrdMetadata stream_grd_events(const std::filesystem::path& grd_path,
                              std::size_t micro_batch_events,
                              const std::function<void(EventBatch&)>& on_batch,
                              const DetectorCalib* calib = nullptr,
                              bool allow_truncated_recovery = false);

struct DecodedRun {
    ContainerMetadata container{};
    TriggerAssociationSummary trigger_summary{};
};

// Unified Layer 2 streaming reader for .dat / .grraw / .grd inputs.
DecodedRun stream_event_batches(
    const std::filesystem::path& input_path,
    const std::function<void(EventBatch&)>& on_batch,
    EventBuilderOptions builder_opts = {},
    std::size_t micro_batch_events = 2048,
    bool allow_truncated_recovery = false);

// Convenience per-event raw reader (Layer 2 callback receives (const EventBatch&, std::size_t slot)).
template <class Callback>
inline DecodedRun for_each_raw_event(
    const std::filesystem::path& input_path,
    Callback&& visit,
    EventBuilderOptions builder_opts = {},
    std::size_t micro_batch_events = 2048,
    bool allow_truncated_recovery = false) {
    return stream_event_batches(
        input_path,
        [&](EventBatch& batch) {
            for (std::size_t i = 0; i < batch.num_events(); ++i) {
                visit(batch, i);
            }
        },
        builder_opts,
        micro_batch_events,
        allow_truncated_recovery);
}

} // namespace gr
