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

namespace detail::record_reader {

inline std::uint32_t standard_known_header_min(RecordKind k) noexcept {
    switch (k) {
    case RecordKind::FileSinkHeaderV0:
    case RecordKind::FileSinkTrailerV0: return 304;
    case RecordKind::FileSinkHeaderV1:
    case RecordKind::FileSinkTrailerV1: return 32;
    case RecordKind::TimeFrameV0:
    case RecordKind::TimeFrameV1: return 24;
    case RecordKind::SubTimeFrameV0:
    case RecordKind::SubTimeFrameV1: return 48;
    case RecordKind::FilterCoinV0: return 48;
    case RecordKind::FilterLogicV1: return 56;
    case RecordKind::HeartbeatFrameV1:
    case RecordKind::TriggerTimeV1: return 16;
    case RecordKind::UnknownSized: return 16;
    }
    return 16;
}

inline RecordView make_view(const RecordHeader& h, ByteSpan rec, std::uint64_t offset) {
    const std::uint32_t base_min = standard_known_header_min(h.kind);
    const std::uint32_t extra_off = (base_min <= h.header_length) ? base_min : h.header_length;
    return RecordView{
        h,
        offset,
        rec,
        rec.first(h.header_length),
        rec.subspan(extra_off, h.header_length - extra_off),
        rec.subspan(h.header_length)};
}

} // namespace detail::record_reader

template <class Visitor>
inline void for_each_child_record(ByteSpan body,
                                  std::uint64_t body_file_offset,
                                  bool allow_unknown_sized,
                                  Visitor&& visitor) {
    std::size_t pos = 0;
    while (pos < body.size()) {
        const std::uint64_t abs_off = body_file_offset + pos;
        ByteSpan rem = body.subspan(pos);
        const auto h_opt = peek_record_header(rem, abs_off, true, allow_unknown_sized);
        const RecordHeader& h = *h_opt;
        if (h.total_length > rem.size()) {
            throw FormatException(ErrorCode::InvalidRecordLength, abs_off,
                                  std::string(record_kind_name(h.kind)) + " exceeds enclosing parent frame");
        }
        const ByteSpan rec_bytes = rem.first(static_cast<std::size_t>(h.total_length));
        visitor(detail::record_reader::make_view(h, rec_bytes, abs_off));
        pos += static_cast<std::size_t>(h.total_length);
    }
}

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
