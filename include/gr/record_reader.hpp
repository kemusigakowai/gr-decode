#pragma once

#include "diagnostic.hpp"
#include "endian.hpp"
#include "span.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace gr {

enum class RecordKind : std::uint8_t {
    FileSinkHeaderV0,
    FileSinkHeaderV1,
    FileSinkTrailerV0,
    FileSinkTrailerV1,
    TimeFrameV0,
    TimeFrameV1,
    SubTimeFrameV0,
    SubTimeFrameV1,
    HeartbeatFrameV1,
    FilterCoinV0,
    FilterLogicV1,
    TriggerTimeV1,
    UnknownSized,
};

inline constexpr unsigned tf_role(std::uint16_t flags) noexcept {
    return static_cast<unsigned>(flags & 0xffu);
}

inline const char* tf_role_name(std::uint16_t flags) noexcept {
    switch (tf_role(flags)) {
    case 0: return "FULL";
    case 1: return "META";
    case 2: return "SLICE";
    default: return "UNKNOWN";
    }
}

const char* record_kind_name(RecordKind kind) noexcept;

struct RecordHeader {
    RecordKind kind{RecordKind::UnknownSized};
    std::uint64_t raw_magic{0};
    std::uint64_t total_length{0};
    std::uint32_t header_length{0};
    std::uint16_t type_flags{0};
    bool is_v1{true};
};

struct RecordView {
    RecordHeader header{};
    std::uint64_t file_offset{0};
    ByteSpan raw_bytes{};
    ByteSpan header_bytes{};
    ByteSpan extra_header_bytes{};
    ByteSpan payload_bytes{};
};

enum class EnvelopePolicy : std::uint8_t {
    RequireCompleteFile = 0, // Must begin with FILESNK and end with matching FILETRL
    AllowMissingTrailer = 1, // Must begin with FILESNK; EOF at record boundary allowed
    RawFramesNoEnvelope = 2, // Online ZeroMQ stream of TIMEFRM / SUBTIME records
};

struct ReaderOptions {
    EnvelopePolicy envelope{EnvelopePolicy::RequireCompleteFile};
    bool allow_unknown_sized_records{false};
    std::uint64_t max_record_bytes{256ull * 1024ull * 1024ull}; // 256 MiB safety cap
};

std::optional<RecordHeader> peek_record_header(ByteSpan available,
                                               std::uint64_t offset,
                                               bool at_end_of_stream,
                                               bool allow_unknown_sized = false);

void for_each_child_record(ByteSpan body,
                           std::uint64_t body_file_offset,
                           bool allow_unknown_sized,
                           const std::function<void(const RecordView&)>& visitor);

class TopLevelStreamReader {
public:
    using Callback = std::function<void(const RecordView&)>;

    explicit TopLevelStreamReader(ReaderOptions opts = {});

    void reset();
    void feed(ByteSpan chunk, const Callback& on_record);
    void finish();

    std::optional<std::uint64_t> run_number() const noexcept { return run_; }
    std::optional<std::uint64_t> start_unixtime() const noexcept { return start_unixtime_; }
    const std::string& run_comment() const noexcept { return run_comment_; }
    std::uint64_t bytes_consumed() const noexcept { return consumed_offset_; }
    bool saw_trailer() const noexcept { return closed_; }

private:
    std::size_t drain_span(ByteSpan span, bool eof, const Callback& on_record);
    void drain(bool eof, const Callback& on_record);
    void validate_top_level(const RecordView& rec);

    ReaderOptions opts_;
    std::vector<std::uint8_t> buffer_;
    std::size_t head_{0};
    std::uint64_t consumed_offset_{0};
    bool saw_first_{false};
    bool first_is_v1_{true};
    bool closed_{false};
    std::optional<std::uint64_t> run_;
    std::optional<std::uint64_t> start_unixtime_;
    std::string run_comment_;
};

void read_record_file(const std::filesystem::path& path,
                      const TopLevelStreamReader::Callback& on_record,
                      ReaderOptions opts = {},
                      std::size_t chunk_bytes = 1024 * 1024);

} // namespace gr
