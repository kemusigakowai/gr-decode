#pragma once

#ifndef GR_DETAIL_DEF
#define GR_DETAIL_DEF
#endif

#include "../record_reader.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <fstream>

namespace gr {
namespace detail::record_reader {

inline constexpr std::uint64_t kFs0 = magic64_le("@FS-HEAD");
inline constexpr std::uint64_t kFs1 = magic64_le("FILESNK");
inline constexpr std::uint64_t kEnd0 = magic64_le("@FS-TRAI");
inline constexpr std::uint64_t kEnd1 = magic64_le("FILETRL");
inline constexpr std::uint64_t kTf0 = magic64_le("@TF-HEAD");
inline constexpr std::uint64_t kTf1 = magic64_le("TIMEFRM");
inline constexpr std::uint64_t kStf0 = magic64_le("STF-HEAD");
inline constexpr std::uint64_t kStf1 = magic64_le("SUBTIME");
inline constexpr std::uint64_t kHbf1 = magic64_le("HRTBEAT");
inline constexpr std::uint64_t kFlt0 = magic64_le("FLT-COIN");
inline constexpr std::uint64_t kFlt1 = magic64_le("FLTLOGI");
inline constexpr std::uint64_t kTrg1 = magic64_le("TRGTIME");

inline bool looks_like_ascii_magic(std::uint64_t m) noexcept {
    bool seen_nul = false;
    int printable = 0;
    for (int i = 0; i < 8; ++i) {
        const unsigned char c = static_cast<unsigned char>((m >> (8 * i)) & 0xffu);
        if (c == 0) {
            seen_nul = true;
        } else if (seen_nul || c < 0x20 || c > 0x7e) {
            return false;
        } else {
            ++printable;
        }
    }
    return printable >= 4;
}

} // namespace detail::record_reader

GR_DETAIL_DEF const char* record_kind_name(RecordKind kind) noexcept {
    switch (kind) {
    case RecordKind::FileSinkHeaderV0: return "@FS-HEAD";
    case RecordKind::FileSinkHeaderV1: return "FILESNK";
    case RecordKind::FileSinkTrailerV0: return "@FS-TRAI";
    case RecordKind::FileSinkTrailerV1: return "FILETRL";
    case RecordKind::TimeFrameV0: return "@TF-HEAD";
    case RecordKind::TimeFrameV1: return "TIMEFRM";
    case RecordKind::SubTimeFrameV0: return "STF-HEAD";
    case RecordKind::SubTimeFrameV1: return "SUBTIME";
    case RecordKind::HeartbeatFrameV1: return "HRTBEAT";
    case RecordKind::FilterCoinV0: return "FLT-COIN";
    case RecordKind::FilterLogicV1: return "FLTLOGI";
    case RecordKind::TriggerTimeV1: return "TRGTIME";
    case RecordKind::UnknownSized: return "UNKNOWN";
    }
    return "UNKNOWN";
}

GR_DETAIL_DEF std::optional<RecordHeader> peek_record_header(ByteSpan available,
                                                             std::uint64_t offset,
                                                             bool at_end_of_stream,
                                                             bool allow_unknown_sized) {
    if (available.size() < 16) {
        if (at_end_of_stream) {
            throw FormatException(ErrorCode::ShortHeader, offset, "short common NestDAQ header (<16 bytes)");
        }
        return std::nullopt;
    }

    const std::uint64_t kind = read_le<std::uint64_t>(available, 0);
    if (kind == detail::record_reader::kFs0 || kind == detail::record_reader::kEnd0 || kind == 304) {
        if (kind == 304) {
            const std::uint64_t inner = read_le<std::uint64_t>(available, 8);
            if (inner == detail::record_reader::kFs0 || inner == detail::record_reader::kEnd0) {
                return RecordHeader{
                    inner == detail::record_reader::kFs0 ? RecordKind::FileSinkHeaderV0 : RecordKind::FileSinkTrailerV0,
                    inner, 304, 304, 0, false};
            }
        } else {
            return RecordHeader{
                kind == detail::record_reader::kFs0 ? RecordKind::FileSinkHeaderV0 : RecordKind::FileSinkTrailerV0,
                kind, 304, 304, 0, false};
        }
    }
    if (kind == detail::record_reader::kTf0) {
        if (available.size() < 24) {
            if (at_end_of_stream) throw FormatException(ErrorCode::ShortHeader, offset, "short @TF-HEAD");
            return std::nullopt;
        }
        return RecordHeader{RecordKind::TimeFrameV0, kind, read_le<std::uint64_t>(available, 16), 24, 0, false};
    }
    if (kind == detail::record_reader::kStf0) {
        if (available.size() < 28) {
            if (at_end_of_stream) throw FormatException(ErrorCode::ShortHeader, offset, "short STF-HEAD");
            return std::nullopt;
        }
        return RecordHeader{RecordKind::SubTimeFrameV0, kind, read_le<std::uint32_t>(available, 24), 48, 0, false};
    }
    if (kind == detail::record_reader::kFlt0) {
        return RecordHeader{RecordKind::FilterCoinV0, kind, 48, 48, 0, false};
    }

    RecordKind rk = RecordKind::UnknownSized;
    std::uint32_t min_hdr = 16;
    if (kind == detail::record_reader::kFs1) { rk = RecordKind::FileSinkHeaderV1; min_hdr = 32; }
    else if (kind == detail::record_reader::kEnd1) { rk = RecordKind::FileSinkTrailerV1; min_hdr = 32; }
    else if (kind == detail::record_reader::kTf1) { rk = RecordKind::TimeFrameV1; min_hdr = 24; }
    else if (kind == detail::record_reader::kStf1) { rk = RecordKind::SubTimeFrameV1; min_hdr = 48; }
    else if (kind == detail::record_reader::kFlt1) { rk = RecordKind::FilterLogicV1; min_hdr = 56; }
    else if (kind == detail::record_reader::kHbf1) { rk = RecordKind::HeartbeatFrameV1; min_hdr = 16; }
    else if (kind == detail::record_reader::kTrg1) { rk = RecordKind::TriggerTimeV1; min_hdr = 16; }
    else if (allow_unknown_sized && detail::record_reader::looks_like_ascii_magic(kind)) {
        rk = RecordKind::UnknownSized;
        min_hdr = 16;
    } else {
        throw FormatException(ErrorCode::UnknownMagic, offset, "unknown NestDAQ record magic");
    }

    const std::uint32_t length = read_le<std::uint32_t>(available, 8);
    const std::uint16_t hdr_len = read_le<std::uint16_t>(available, 12);
    const std::uint16_t flags = read_le<std::uint16_t>(available, 14);
    if (hdr_len < min_hdr) {
        throw FormatException(ErrorCode::ShortHeader, offset,
                              std::string("short NestDAQ header for ") + record_kind_name(rk));
    }
    if (length < hdr_len) {
        throw FormatException(ErrorCode::InvalidRecordLength, offset,
                              std::string("record total length smaller than header length in ") + record_kind_name(rk));
    }
    return RecordHeader{rk, kind, length, hdr_len, flags, true};
}

GR_DETAIL_DEF void for_each_child_record(ByteSpan body,
                                         std::uint64_t body_file_offset,
                                         bool allow_unknown_sized,
                                         const std::function<void(const RecordView&)>& visitor) {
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

GR_DETAIL_DEF TopLevelStreamReader::TopLevelStreamReader(ReaderOptions opts) : opts_(opts) {}

GR_DETAIL_DEF void TopLevelStreamReader::reset() {
    buffer_.clear();
    head_ = 0;
    consumed_offset_ = 0;
    saw_first_ = false;
    first_is_v1_ = true;
    closed_ = false;
    run_.reset();
    start_unixtime_.reset();
    run_comment_.clear();
}

GR_DETAIL_DEF void TopLevelStreamReader::feed(ByteSpan chunk, const Callback& on_record) {
    if (chunk.empty()) return;
    if (head_ < buffer_.size()) {
        auto append_up_to = [&](std::size_t target) -> bool {
            const std::size_t have = buffer_.size() - head_;
            if (have >= target) return true;
            const std::size_t need = std::min(target - have, chunk.size());
            buffer_.insert(buffer_.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(need));
            chunk = chunk.subspan(need);
            return (buffer_.size() - head_) >= target;
        };

        if (closed_) {
            throw FormatException(ErrorCode::DataAfterTrailer, consumed_offset_, "record follows FileSink trailer");
        }
        if (!append_up_to(16)) return;

        ByteSpan rem(buffer_.data() + head_, buffer_.size() - head_);
        auto h_opt = peek_record_header(rem, consumed_offset_, false, opts_.allow_unknown_sized_records);
        if (!h_opt) {
            const std::uint64_t kind = read_le<std::uint64_t>(rem, 0);
            const std::size_t min_hdr = (kind == detail::record_reader::kStf0) ? 28u : 24u;
            if (!append_up_to(min_hdr)) return;
            rem = ByteSpan(buffer_.data() + head_, buffer_.size() - head_);
            h_opt = peek_record_header(rem, consumed_offset_, false, opts_.allow_unknown_sized_records);
            if (!h_opt) return;
        }

        const RecordHeader& h = *h_opt;
        if (h.total_length > opts_.max_record_bytes) {
            throw FormatException(ErrorCode::InvalidRecordLength, consumed_offset_,
                                  "record length exceeds configured max_record_bytes");
        }
        if (!append_up_to(static_cast<std::size_t>(h.total_length))) return;

        drain(false, on_record);
        if (chunk.empty() || head_ < buffer_.size()) return;
    }

    buffer_.clear();
    head_ = 0;
    const std::size_t used = drain_span(chunk, false, on_record);
    if (used < chunk.size()) {
        const ByteSpan tail = chunk.subspan(used);
        buffer_.assign(tail.begin(), tail.end());
    }
}

GR_DETAIL_DEF void TopLevelStreamReader::finish() {
    const std::size_t rem_size = buffer_.size() - head_;
    if (!saw_first_ && rem_size == 0) {
        if (opts_.envelope != EnvelopePolicy::RawFramesNoEnvelope) {
            throw FormatException(ErrorCode::EmptyInput, 0, "empty NestDAQ input stream");
        }
        return;
    }
    if (rem_size > 0) {
        ByteSpan rem(buffer_.data() + head_, rem_size);
        const auto h_opt = peek_record_header(rem, consumed_offset_, true, opts_.allow_unknown_sized_records);
        if (h_opt && h_opt->total_length > opts_.max_record_bytes) {
            throw FormatException(ErrorCode::InvalidRecordLength, consumed_offset_,
                                  "record length exceeds configured max_record_bytes");
        }
        throw FormatException(ErrorCode::TruncatedRecord, consumed_offset_,
                              "truncated NestDAQ record at end of stream");
    }
    if (opts_.envelope == EnvelopePolicy::RequireCompleteFile && !closed_) {
        throw FormatException(ErrorCode::MissingTrailer, consumed_offset_, "missing FileSink trailer");
    }
}

GR_DETAIL_DEF std::size_t TopLevelStreamReader::drain_span(ByteSpan span, bool eof, const Callback& on_record) {
    std::size_t pos = 0;
    while (pos < span.size()) {
        ByteSpan rem = span.subspan(pos);
        if (closed_) {
            throw FormatException(ErrorCode::DataAfterTrailer, consumed_offset_, "record follows FileSink trailer");
        }
        const auto h_opt = peek_record_header(rem, consumed_offset_, eof, opts_.allow_unknown_sized_records);
        if (!h_opt) break;
        const RecordHeader& h = *h_opt;
        if (h.total_length > opts_.max_record_bytes) {
            throw FormatException(ErrorCode::InvalidRecordLength, consumed_offset_,
                                  "record length exceeds configured max_record_bytes");
        }
        if (rem.size() < h.total_length) break;

        const ByteSpan rec_bytes = rem.first(static_cast<std::size_t>(h.total_length));
        const RecordView view = detail::record_reader::make_view(h, rec_bytes, consumed_offset_);
        validate_top_level(view);
        if (on_record) on_record(view);

        pos += static_cast<std::size_t>(h.total_length);
        consumed_offset_ += h.total_length;
    }
    return pos;
}

GR_DETAIL_DEF void TopLevelStreamReader::drain(bool eof, const Callback& on_record) {
    if (head_ < buffer_.size()) {
        ByteSpan rem(buffer_.data() + head_, buffer_.size() - head_);
        head_ += drain_span(rem, eof, on_record);
    }
    if (head_ == buffer_.size()) {
        buffer_.clear();
        head_ = 0;
    }
}

GR_DETAIL_DEF void TopLevelStreamReader::validate_top_level(const RecordView& rec) {
    const auto k = rec.header.kind;
    const bool is_fs = (k == RecordKind::FileSinkHeaderV0 || k == RecordKind::FileSinkHeaderV1);
    const bool is_trl = (k == RecordKind::FileSinkTrailerV0 || k == RecordKind::FileSinkTrailerV1);

    auto capture_fs_metadata = [&](const RecordView& r) {
        run_ = read_le<std::uint64_t>(r.raw_bytes, 24);
        if (r.raw_bytes.size() >= 40) {
            const std::uint64_t ts = read_le<std::uint64_t>(r.raw_bytes, 32);
            if (ts != 0) start_unixtime_ = ts;
        }
        if (r.raw_bytes.size() > 48) {
            const std::size_t max_end = std::min<std::size_t>(r.raw_bytes.size(), 304);
            std::string com;
            for (std::size_t i = 48; i < max_end; ++i) {
                const char c = static_cast<char>(r.raw_bytes[i]);
                if (c == '\0') break;
                com.push_back(c);
            }
            if (!com.empty()) run_comment_ = std::move(com);
        }
    };

    if (!saw_first_) {
        saw_first_ = true;
        if (opts_.envelope != EnvelopePolicy::RawFramesNoEnvelope) {
            if (!is_fs) {
                throw FormatException(ErrorCode::UnknownMagic, rec.file_offset,
                                      "first record must be FILESNK/@FS-HEAD");
            }
            if (!rec.payload_bytes.empty()) {
                throw FormatException(ErrorCode::InvalidRecordLength, rec.file_offset,
                                      "unexpected FileSink header payload");
            }
            first_is_v1_ = (k == RecordKind::FileSinkHeaderV1);
            capture_fs_metadata(rec);
            return;
        }
        if (is_fs) {
            first_is_v1_ = (k == RecordKind::FileSinkHeaderV1);
            capture_fs_metadata(rec);
            return;
        }
    } else if (is_fs) {
        if (opts_.envelope != EnvelopePolicy::RawFramesNoEnvelope) {
            throw FormatException(ErrorCode::DuplicateFileHeader, rec.file_offset,
                                  "duplicate or misplaced FileSink header");
        }
        capture_fs_metadata(rec);
        return;
    }

    if (is_trl) {
        if (!rec.payload_bytes.empty()) {
            throw FormatException(ErrorCode::InvalidRecordLength, rec.file_offset,
                                  "unexpected FileSink trailer payload");
        }
        const bool trl_v1 = (k == RecordKind::FileSinkTrailerV1);
        const std::uint64_t trl_run = read_le<std::uint64_t>(rec.raw_bytes, 24);
        if (opts_.envelope != EnvelopePolicy::RawFramesNoEnvelope) {
            if (trl_v1 != first_is_v1_ || !run_ || trl_run != *run_) {
                throw FormatException(ErrorCode::TrailerMismatch, rec.file_offset,
                                      "FileSink trailer version or run mismatch");
            }
            closed_ = true;
        }
        return;
    }

    const bool valid_top = (k == RecordKind::TimeFrameV0 || k == RecordKind::TimeFrameV1 ||
                            k == RecordKind::SubTimeFrameV0 || k == RecordKind::SubTimeFrameV1 ||
                            (opts_.allow_unknown_sized_records && k == RecordKind::UnknownSized));
    if (!valid_top) {
        throw FormatException(ErrorCode::UnknownMagic, rec.file_offset,
                              std::string("unexpected top-level record ") + record_kind_name(k));
    }
}

GR_DETAIL_DEF void read_record_file(const std::filesystem::path& path,
                                    const TopLevelStreamReader::Callback& on_record,
                                    ReaderOptions opts,
                                    std::size_t chunk_bytes) {
    if (chunk_bytes == 0) chunk_bytes = 1024 * 1024;
    std::ifstream in;
    in.rdbuf()->pubsetbuf(nullptr, 0);
    in.open(path, std::ios::binary);
    if (!in) {
        throw FormatException(ErrorCode::IoError, 0, "cannot open input file: " + path.string());
    }
    TopLevelStreamReader reader(opts);
    std::vector<std::uint8_t> buf(chunk_bytes);
    while (in) {
        in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        const auto got = static_cast<std::size_t>(in.gcount());
        if (got > 0) reader.feed(ByteSpan(buf.data(), got), on_record);
    }
    if (in.bad()) {
        throw FormatException(ErrorCode::IoError, reader.bytes_consumed(), "I/O error while reading file");
    }
    reader.finish();
}

} // namespace gr
