#pragma once

#ifndef GR_DETAIL_DEF
#define GR_DETAIL_DEF
#endif

#include "../amaneq.hpp"
#include "../endian.hpp"
#include "../quality.hpp"
#include "../storage.hpp"
#include "chunk_workers.hpp"
#include "event_copy.hpp"
#include "grd_split.hpp"

#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <zstd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <memory>
#include <random>
#include <sstream>
#include <stdexcept>

namespace gr {
namespace detail::storage {

inline thread_local unsigned chunk_jobs = 1;

inline constexpr std::uint64_t kGrdMagicHeader = magic64_le("GRD1\x0d\x0a\x1a\x0a");
inline constexpr std::uint64_t kGrdMagicChunk = magic64_le("GRD1CHNK");
inline constexpr std::uint64_t kGrdMagicIndex = magic64_le("GRD1IDX1");
inline constexpr std::uint64_t kGrdMagicEnd = magic64_le("GRD1END1");
inline constexpr std::uint64_t kMagicRawTap = magic64_le("GRRAW001");

inline constexpr std::uint8_t kGrdOriginAmaneq = 1;
inline constexpr std::size_t kGrdHeaderSize = 384;
inline constexpr std::size_t kGrdChunkHeaderSize = 32;
inline constexpr std::uint32_t kMaxChunkUncompressed = 64u * 1024u * 1024u;
inline constexpr std::uint64_t kMaxGrdChunks = 16ull * 1024ull * 1024ull;
inline constexpr std::uint64_t kMaxGrdFooterMetaBytes = 16ull * 1024ull * 1024ull;
inline constexpr std::uint32_t kMaxRawTapParts = 4096u;
inline constexpr std::uint64_t kMaxRawTapMessageBytes = 64ull * 1024ull * 1024ull;

struct GrdCorruptError : public std::runtime_error {
    using std::runtime_error::runtime_error;
};

inline void check_io(bool ok, const std::string& msg) {
    if (!ok) throw std::runtime_error(msg);
}

inline void check_grd_format(bool ok, const std::string& msg) {
    if (!ok) throw GrdCorruptError(msg);
}

inline std::uint64_t next_temp_nonce() noexcept {
    static std::atomic<std::uint64_t> seq{1};
    const std::uint64_t s = seq.fetch_add(1, std::memory_order_relaxed);
    std::random_device rd;
    const std::uint64_t r = (static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd());
    return r ^ (s * 0x9e3779b97f4a7c15ull);
}

inline std::vector<std::uint8_t> synth_envelope_v1(bool trailer, std::uint64_t run) {
    std::vector<std::uint8_t> rec(304, 0);
    const std::uint64_t m = magic64_le(trailer ? "FILETRL" : "FILESNK");
    for (int i = 0; i < 8; ++i) rec[i] = static_cast<std::uint8_t>((m >> (8 * i)) & 0xffu);
    const std::uint32_t total = 304;
    for (int i = 0; i < 4; ++i) rec[8 + i] = static_cast<std::uint8_t>((total >> (8 * i)) & 0xffu);
    const std::uint16_t hlen = 304;
    rec[12] = static_cast<std::uint8_t>(hlen & 0xffu);
    rec[13] = static_cast<std::uint8_t>((hlen >> 8) & 0xffu);
    for (int i = 0; i < 8; ++i) rec[24 + i] = static_cast<std::uint8_t>((run >> (8 * i)) & 0xffu);
    return rec;
}

class ChunkEncoder {
public:
    ChunkEncoder() = default;
    ChunkEncoder(const ChunkEncoder&) = delete;
    ChunkEncoder& operator=(const ChunkEncoder&) = delete;

    ByteSpan compress(ByteSpan src) {
        check_io(split3::transform<false>(src, filtered_), "invalid GRD1 rev3 input columns");
        out_.resize(ZSTD_compressBound(src.size()));
        if (!ctx_) ctx_.reset(ZSTD_createCCtx());
        if (!ctx_) throw std::bad_alloc();
        const std::size_t n = ZSTD_compressCCtx(
            ctx_.get(), out_.data(), out_.size(), filtered_.data(), filtered_.size(), 3);
        if (ZSTD_isError(n)) throw std::runtime_error(ZSTD_getErrorName(n));
        return {out_.data(), n};
    }

private:
    std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> ctx_{nullptr, ZSTD_freeCCtx};
    std::vector<std::uint8_t> filtered_;
    std::vector<std::uint8_t> out_;
};

class ChunkDecoder {
public:
    ChunkDecoder() = default;
    ChunkDecoder(const ChunkDecoder&) = delete;
    ChunkDecoder& operator=(const ChunkDecoder&) = delete;

    ByteSpan decompress(ByteSpan src, std::size_t expected_len) {
        check_grd_format(expected_len <= kMaxChunkUncompressed,
                         "GRD1 chunk uncompressed size exceeds safety limit");
        filtered_.resize(expected_len);
        if (!ctx_) ctx_.reset(ZSTD_createDCtx());
        if (!ctx_) throw std::bad_alloc();
        const std::size_t n = ZSTD_decompressDCtx(
            ctx_.get(), filtered_.data(), expected_len, src.data(), src.size());
        check_grd_format(!ZSTD_isError(n) && n == expected_len &&
                             split3::transform<true>(filtered_, out_),
                         "bad GRD1 rev3 split3/zstd payload");
        return out_;
    }

    std::vector<std::uint8_t>& comp_scratch() noexcept { return comp_; }

private:
    std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> ctx_{nullptr, ZSTD_freeDCtx};
    std::vector<std::uint8_t> filtered_;
    std::vector<std::uint8_t> comp_;
    std::vector<std::uint8_t> out_;
};

struct Crc32Slice8Tables {
    std::array<std::array<std::uint32_t, 256>, 8> t{};
};

constexpr Crc32Slice8Tables make_crc32_slice8_tables() noexcept {
    Crc32Slice8Tables tbl{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t c = i;
        for (int k = 0; k < 8; ++k) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        tbl.t[0][i] = c;
    }
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t c = tbl.t[0][i];
        for (std::size_t s = 1; s < 8; ++s) {
            c = tbl.t[0][c & 0xffu] ^ (c >> 8);
            tbl.t[s][i] = c;
        }
    }
    return tbl;
}

inline constexpr Crc32Slice8Tables kCrc32Tables = make_crc32_slice8_tables();

inline std::uint32_t crc32_update(std::uint32_t crc, ByteSpan data) noexcept {
    std::size_t i = 0;
    const std::size_t n = data.size();
    const std::uint8_t* p = data.data();
    while (i + 8 <= n) {
        const std::uint32_t lo = read_le<std::uint32_t>(ByteSpan(p + i, 4), 0) ^ crc;
        const std::uint32_t hi = read_le<std::uint32_t>(ByteSpan(p + i + 4, 4), 0);
        crc = kCrc32Tables.t[7][lo & 0xffu] ^
              kCrc32Tables.t[6][(lo >> 8) & 0xffu] ^
              kCrc32Tables.t[5][(lo >> 16) & 0xffu] ^
              kCrc32Tables.t[4][(lo >> 24) & 0xffu] ^
              kCrc32Tables.t[3][hi & 0xffu] ^
              kCrc32Tables.t[2][(hi >> 8) & 0xffu] ^
              kCrc32Tables.t[1][(hi >> 16) & 0xffu] ^
              kCrc32Tables.t[0][(hi >> 24) & 0xffu];
        i += 8;
    }
    while (i < n) {
        crc = kCrc32Tables.t[0][(crc ^ p[i]) & 0xffu] ^ (crc >> 8);
        ++i;
    }
    return crc;
}

inline std::uint32_t compute_crc32(ByteSpan data) noexcept {
    return crc32_update(0xffffffffu, data) ^ 0xffffffffu;
}

inline void write_grd_file_header(std::ostream& out, const GrdMetadata& meta) {
    std::vector<std::uint8_t> hdr;
    hdr.reserve(kGrdHeaderSize);
    append_le<std::uint64_t>(hdr, kGrdMagicHeader);                                    // 0..7
    append_le<std::uint16_t>(hdr, meta.format_version);                                // 8..9
    hdr.push_back(kGrdOriginAmaneq);                                                   // 10 (AMANEQ-only)
    hdr.push_back(meta.flags);                                                         // 11
    append_le<std::uint32_t>(hdr, static_cast<std::uint32_t>(meta.compression_level)); // 12..15
    append_le<std::uint64_t>(hdr, meta.run);                                           // 16..23
    append_le<std::uint64_t>(hdr, meta.start_unixtime);                                // 24..31
    append_le<std::uint64_t>(hdr, meta.total_events);                                  // 32..39
    append_le<std::uint64_t>(hdr, meta.total_items);                                   // 40..47
    append_le<std::uint64_t>(hdr, meta.total_meta_frames);                             // 48..55
    append_le<std::uint64_t>(hdr, meta.dropped_empty_meta_frames);                     // 56..63
    append_le<std::uint64_t>(hdr, meta.total_hbf_frames);                              // 64..71
    append_le<std::uint64_t>(hdr, meta.total_throttling_words);                        // 72..79
    append_le<std::uint32_t>(hdr, meta.min_hbf_id);                                    // 80..83
    append_le<std::uint32_t>(hdr, meta.max_hbf_id);                                    // 84..87
    append_le<std::uint64_t>(hdr, meta.slice_frames);                                  // 88..95
    append_le<std::uint64_t>(hdr, meta.full_timeframes);                               // 96..103
    append_le<std::uint64_t>(hdr, meta.raw_leading_words);                             // 104..111
    append_le<std::uint64_t>(hdr, meta.raw_trailing_words);                            // 112..119
    append_le<std::uint64_t>(hdr, 0ull);                                               // 120..127 (reserved)

    std::array<std::uint8_t, 256> com{};
    const std::size_t ncopy = std::min<std::size_t>(255, meta.run_comment.size());
    std::memcpy(com.data(), meta.run_comment.data(), ncopy);
    hdr.insert(hdr.end(), com.begin(), com.end());                                     // 128..383
    check_io(hdr.size() == kGrdHeaderSize, "internal GRD1 header size mismatch");
    out.write(reinterpret_cast<const char*>(hdr.data()), static_cast<std::streamsize>(hdr.size()));
}

inline GrdMetadata parse_grd_file_header(ByteSpan hdr) {
    check_io(hdr.size() >= kGrdHeaderSize && read_le<std::uint64_t>(hdr, 0) == kGrdMagicHeader,
             "not a valid GRD1 (.grd) file");
    GrdMetadata m{};
    m.format_version = read_le<std::uint16_t>(hdr, 8);
    check_io(m.format_version == 3, "expected GRD revision 3 (regenerate from .dat or .grraw)");
    const std::uint8_t orig = hdr[10];
    check_io(orig == kGrdOriginAmaneq,
             "unsupported GRD1 origin (gr-decode v2.0 supports AMANEQ-only .grd)");
    m.flags = hdr[11];
    m.acquisition.sampled = (m.flags & grd_flag::kSampledOnlineTap) != 0;
    m.acquisition.tap = m.acquisition.sampled;
    m.compression_level = static_cast<int>(read_le<std::uint32_t>(hdr, 12));
    m.run = read_le<std::uint64_t>(hdr, 16);
    m.start_unixtime = read_le<std::uint64_t>(hdr, 24);
    m.total_events = read_le<std::uint64_t>(hdr, 32);
    m.total_items = read_le<std::uint64_t>(hdr, 40);
    m.declared_events = m.total_events;
    m.declared_items = m.total_items;
    m.recovered_events = m.total_events;
    m.recovered_items = m.total_items;
    m.total_meta_frames = read_le<std::uint64_t>(hdr, 48);
    m.dropped_empty_meta_frames = read_le<std::uint64_t>(hdr, 56);
    m.total_hbf_frames = read_le<std::uint64_t>(hdr, 64);
    m.total_throttling_words = read_le<std::uint64_t>(hdr, 72);
    m.has_hbf_range = m.total_events > 0;
    m.min_hbf_id = read_le<std::uint32_t>(hdr, 80);
    m.max_hbf_id = read_le<std::uint32_t>(hdr, 84);
    m.declared_min_hbf_id = m.min_hbf_id;
    m.declared_max_hbf_id = m.max_hbf_id;
    m.slice_frames = read_le<std::uint64_t>(hdr, 88);
    m.full_timeframes = read_le<std::uint64_t>(hdr, 96);
    m.raw_leading_words = read_le<std::uint64_t>(hdr, 104);
    m.raw_trailing_words = read_le<std::uint64_t>(hdr, 112);

    for (std::size_t i = 128; i < kGrdHeaderSize; ++i) {
        const char c = static_cast<char>(hdr[i]);
        if (c == '\0') break;
        m.run_comment.push_back(c);
    }

    m.trigger_summary.meta_frames = m.total_meta_frames;
    m.trigger_summary.slice_frames = m.slice_frames;
    m.trigger_summary.full_timeframes = m.full_timeframes;
    m.trigger_summary.total_hbf_frames = m.total_hbf_frames;
    m.trigger_summary.raw_throttling_words = m.total_throttling_words;
    m.trigger_summary.raw_leading_words = m.raw_leading_words;
    m.trigger_summary.raw_trailing_words = m.raw_trailing_words;
    return m;
}

class BinaryCursor {
public:
    explicit BinaryCursor(ByteSpan sp) : sp_(sp) {}

    bool empty() const noexcept { return pos_ == sp_.size(); }
    std::size_t remaining() const noexcept { return sp_.size() - pos_; }

    template <class T>
    T get_le() {
        check_grd_format(pos_ + sizeof(T) <= sp_.size(), "truncated GRD1 binary payload");
        const T v = read_le<T>(sp_, pos_);
        pos_ += sizeof(T);
        return v;
    }

    std::uint8_t get_u8() {
        check_grd_format(pos_ + 1 <= sp_.size(), "truncated GRD1 byte");
        return sp_[pos_++];
    }

    std::string get_str() {
        const std::uint16_t n = get_le<std::uint16_t>();
        check_grd_format(pos_ + n <= sp_.size(), "truncated GRD1 string");
        std::string s(reinterpret_cast<const char*>(sp_.data() + pos_), n);
        pos_ += n;
        return s;
    }

private:
    ByteSpan sp_;
    std::size_t pos_{0};
};

inline void append_str(std::vector<std::uint8_t>& dst, const std::string& s) {
    const auto n = static_cast<std::uint16_t>(std::min<std::size_t>(s.size(), 65535u));
    append_le<std::uint16_t>(dst, n);
    dst.insert(dst.end(), s.begin(), s.begin() + n);
}

template <class Batch, class Visit>
inline void event_columns(Batch& b, Visit visit) {
    static_assert(sizeof(TriggerMatchStatus) == 1);
    visit(b.event_index);
    visit(b.run);
    visit(b.frame_seq);
    visit(b.file_offset);
    visit(b.tf_id);
    visit(b.tf_type);
    visit(b.has_heartbeat);
    visit(b.hbf_id);
    visit(b.has_trigger);
    visit(b.meta_frame_seq);
    visit(b.trigger_index);
    visit(b.trigger_time_4ns);
    visit(b.trigger_raw_type);
    visit(b.trigger_window_flags);
    visit(b.trigger_status);
    visit(b.expected_fem_mask);
    visit(b.received_fem_mask);
    visit(b.status_flags);
}

inline void encode_amaneq_batch_chunk_into(const EventBatch& batch, std::vector<std::uint8_t>& raw) {
    const auto nev = static_cast<std::uint32_t>(batch.num_events());
    const bool has_boards = (batch.board_offsets.size() == batch.num_events() + 1);
    const auto nboards = static_cast<std::uint32_t>(has_boards ? batch.boards.size() : 0);
    const auto nhits = static_cast<std::uint32_t>(batch.raw_hits.size());

    raw.clear();
    const std::size_t needed = 12 + static_cast<std::size_t>(nev) * split3::event_bytes +
                               static_cast<std::size_t>(nboards) * 6 +
                               static_cast<std::size_t>(nhits) * 24;
    check_io(needed <= kMaxChunkUncompressed, "GRD event chunk exceeds 64 MiB");
    raw.resize(needed);
    using split3::put;
    auto* p = raw.data();
    put(p, nev);
    put(p + 4, nboards);
    put(p + 8, nhits);
    p += 12;
    event_columns(batch, [&](const auto& col) {
        using T = typename std::decay_t<decltype(col)>::value_type;
        check_io(col.size() >= nev, "short event column");
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        if (nev) std::memcpy(p, col.data(), nev * sizeof(T));
#else
        for (std::size_t i = 0; i < nev; ++i) {
            put(p + i * sizeof(T), static_cast<std::make_unsigned_t<T>>(col[i]));
        }
#endif
        p += nev * sizeof(T);
    });
    for (std::size_t i = 0; i < nev; ++i) {
        put<std::uint16_t>(p + 2 * i,
                           static_cast<std::uint16_t>(has_boards ? batch.board_offsets[i + 1] - batch.board_offsets[i] : 0));
        put<std::uint32_t>(p + 2 * nev + 4 * i,
                           static_cast<std::uint32_t>(batch.raw_hit_offsets[i + 1] - batch.raw_hit_offsets[i]));
    }
    p += 6 * nev;
    for (std::size_t i = 0; i < nboards; ++i) {
        put(p + 4 * i, batch.boards[i].fem_id);
        put(p + 4 * nboards + 2 * i, batch.boards[i].hb_flags);
    }
    p += 6 * nboards;
    const auto n = nhits;
    for (std::size_t i = 0; i < n; ++i) {
        const auto& h = batch.raw_hits[i];
        put(p + 4 * i, h.fem_id);
        put(p + 4 * n + 2 * i, h.fem_type);
        put(p + 6 * n + 2 * i, h.channel);
        p[8 * n + i] = h.word_tag;
        p[9 * n + i] = static_cast<std::uint8_t>(h.has_tot ? 1u : 0u);
        put<std::uint16_t>(p + 10 * n + 2 * i, static_cast<std::uint16_t>(h.hb_epoch_offset));
        put(p + 12 * n + 4 * i, h.raw_tdc);
        put(p + 16 * n + 4 * i, h.raw_tot);
        put(p + 20 * n + 4 * i, h.raw_order);
    }
}

struct ChunkCounts {
    std::uint32_t events{0};
    std::uint32_t hits{0};
    std::uint32_t low{0};
    std::uint32_t high{0};
    bool seen{false};
};

inline ChunkCounts decode_columns(ByteSpan raw, EventBatch* dst, const DetectorCalib* calib) {
    using split3::get;
    using U = std::uint32_t;
    using S = std::uint16_t;
    check_grd_format(split3::valid_layout(raw), "invalid AMANEQ column lengths");
    const U e = get<U>(raw.data()), b = get<U>(raw.data() + 4), n = get<U>(raw.data() + 8);
    ChunkCounts result{e, n, 0, 0, false};
    const auto* p = raw.data() + 12;
    const auto* counts = p + (split3::event_bytes - 6) * e;
    const auto base = dst ? dst->num_events() : 0;
    if (dst) {
        event_columns(*dst, [&](auto& col) {
            using T = typename std::decay_t<decltype(col)>::value_type;
            col.resize(base + e);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
            if (e) std::memcpy(col.data() + base, p, e * sizeof(T));
#else
            for (std::size_t i = 0; i < e; ++i) {
                col[base + i] = static_cast<T>(get<std::make_unsigned_t<T>>(p + i * sizeof(T)));
            }
#endif
            p += e * sizeof(T);
        });
        check_grd_format(p == counts, "GRD event layout mismatch");
        dst->reference_count.resize(base + e, 0);
        dst->board_offsets.resize(base + e + 1);
        dst->raw_hit_offsets.resize(base + e + 1);
        for (auto* v : {&dst->signal_offsets, &dst->plane_hit_offsets, &dst->cluster_offsets,
                        &dst->member_offsets, &dst->track_offsets}) {
            v->resize(base + e + 1, 0);
        }
    }
    std::uint64_t boards = 0, hits = 0;
    for (std::size_t i = 0; i < e; ++i) {
        boards += get<S>(counts + 2 * i);
        hits += get<U>(counts + 2 * e + 4 * i);
        if (dst) {
            dst->board_offsets[base + i + 1] = dst->boards.size() + boards;
            dst->raw_hit_offsets[base + i + 1] = dst->raw_hits.size() + hits;
        }
        if (raw[12 + 38 * e + i]) {
            const auto hb = get<U>(raw.data() + 12 + 39 * e + 4 * i);
            result.low = result.seen ? std::min(result.low, hb) : hb;
            result.high = result.seen ? std::max(result.high, hb) : hb;
            result.seen = true;
        }
    }
    check_grd_format(boards == b && hits == n, "corrupted GRD1 board/hit offset sum");
    if (!dst) return result;
    p = counts + 6 * e;
    const std::size_t base_b = dst->boards.size();
    dst->boards.resize(base_b + b);
    auto* bd = dst->boards.data() + base_b;
    for (std::size_t i = 0; i < b; ++i) {
        bd[i] = ObservedBoard{get<U>(p + 4 * i), get<S>(p + 4 * b + 2 * i)};
    }
    p += 6 * b;
    const std::size_t base_h = dst->raw_hits.size();
    dst->raw_hits.resize(base_h + n);
    auto* hd = dst->raw_hits.data() + base_h;
    for (std::size_t i = 0; i < n; ++i) {
        hd[i] = RawHit{get<U>(p + 4 * i), get<S>(p + 4 * n + 2 * i), get<S>(p + 6 * n + 2 * i),
                       p[8 * n + i], p[9 * n + i] != 0, static_cast<std::int16_t>(get<S>(p + 10 * n + 2 * i)),
                       get<U>(p + 12 * n + 4 * i), get<U>(p + 16 * n + 4 * i), get<U>(p + 20 * n + 4 * i)};
    }
    apply_fem_quality(*dst, calib);
    return result;
}

inline void decode_amaneq_batch_chunk(ByteSpan raw, EventBatch& out, const DetectorCalib* calib) {
    (void)decode_columns(raw, &out, calib);
}

inline void write_payload(std::ostream& out,
                          GrdMetadata& meta,
                          ByteSpan payload_to_write,
                          std::uint32_t raw_len,
                          std::uint32_t crc,
                          std::uint32_t event_count,
                          std::uint64_t first_event_idx,
                          std::uint32_t first_hbf,
                          std::uint32_t last_hbf,
                          bool valid_hbf) {
    const auto chunk_off = static_cast<std::uint64_t>(out.tellp());
    const auto comp_len = static_cast<std::uint32_t>(payload_to_write.size());
    std::array<std::uint8_t, kGrdChunkHeaderSize> chdr{};
    {
        std::vector<std::uint8_t> tmp;
        tmp.reserve(kGrdChunkHeaderSize);
        append_le<std::uint64_t>(tmp, kGrdMagicChunk);
        append_le<std::uint32_t>(tmp, raw_len);
        append_le<std::uint32_t>(tmp, comp_len);
        append_le<std::uint32_t>(tmp, crc);
        append_le<std::uint32_t>(tmp, event_count);
        append_le<std::uint32_t>(tmp, first_hbf);
        append_le<std::uint32_t>(tmp, last_hbf);
        std::memcpy(chdr.data(), tmp.data(), kGrdChunkHeaderSize);
    }
    out.write(reinterpret_cast<const char*>(chdr.data()), static_cast<std::streamsize>(chdr.size()));
    out.write(reinterpret_cast<const char*>(payload_to_write.data()),
              static_cast<std::streamsize>(payload_to_write.size()));
    check_io(bool(out), "I/O error writing GRD1 compressed chunk");

    meta.chunks.push_back(GrdChunkIndexEntry{
        chunk_off, raw_len, comp_len, crc, event_count, first_event_idx, first_hbf, last_hbf});
    if (valid_hbf || first_hbf != 0 || last_hbf != 0) {
        if (!meta.has_hbf_range) {
            meta.has_hbf_range = true;
            meta.min_hbf_id = first_hbf;
            meta.max_hbf_id = last_hbf;
        } else {
            meta.min_hbf_id = std::min(meta.min_hbf_id, first_hbf);
            meta.max_hbf_id = std::max(meta.max_hbf_id, last_hbf);
        }
    }
}

inline void read_chunk_payload(std::istream& in, ChunkDecoder& inflater, std::uint32_t comp_len) {
    auto& comp = inflater.comp_scratch();
    if (comp.size() < comp_len) comp.resize(comp_len);
    if (comp_len > 0) {
        in.read(reinterpret_cast<char*>(comp.data()), static_cast<std::streamsize>(comp_len));
        if (in.bad()) throw std::runtime_error("I/O error reading GRD1 chunk payload");
        check_grd_format(bool(in), "truncated GRD1 chunk payload");
    }
}

inline ByteSpan unpack_chunk(ChunkDecoder& inflater, const GrdChunkIndexEntry& entry) {
    const auto raw_len = entry.uncompressed_bytes;
    const auto comp_len = entry.compressed_bytes;
    const auto expected_crc = entry.crc32;
    const auto& comp = inflater.comp_scratch();
    const ByteSpan comp_span(comp.data(), comp_len);
    const ByteSpan raw = (comp_len == raw_len) ? comp_span : inflater.decompress(comp_span, raw_len);
    check_grd_format(compute_crc32(raw) == expected_crc,
                     "GRD1 chunk CRC32 mismatch (corrupted compressed chunk)");
    return raw;
}

inline void read_chunk(std::istream& in,
                       const GrdChunkIndexEntry& entry,
                       ChunkDecoder& inflater,
                       bool sequential = false) {
    if (!sequential) {
        in.clear();
        in.seekg(static_cast<std::streamoff>(entry.chunk_file_offset));
        if (!in) throw std::runtime_error("I/O error seeking GRD1 chunk");
    }
    std::array<std::uint8_t, kGrdChunkHeaderSize> chdr{};
    in.read(reinterpret_cast<char*>(chdr.data()), static_cast<std::streamsize>(chdr.size()));
    if (in.bad()) throw std::runtime_error("I/O error reading GRD1 chunk header");
    check_grd_format(bool(in) && read_le<std::uint64_t>(chdr, 0) == kGrdMagicChunk,
                     "corrupted GRD1 chunk header magic");
    const std::uint32_t raw_len = read_le<std::uint32_t>(chdr, 8);
    const std::uint32_t comp_len = read_le<std::uint32_t>(chdr, 12);
    const std::uint32_t expected_crc = read_le<std::uint32_t>(chdr, 16);
    const std::uint32_t hdr_ev_cnt = read_le<std::uint32_t>(chdr, 20);
    check_grd_format(raw_len == entry.uncompressed_bytes &&
                         comp_len == entry.compressed_bytes &&
                         expected_crc == entry.crc32 &&
                         hdr_ev_cnt == entry.event_count &&
                         raw_len <= kMaxChunkUncompressed && comp_len <= raw_len,
                     "GRD1 chunk header mismatch or exceeds safety bound");
    read_chunk_payload(in, inflater, comp_len);
}

inline ByteSpan decode_one_grd_chunk(std::istream& in,
                                     const GrdChunkIndexEntry& entry,
                                     ChunkDecoder& inflater) {
    read_chunk(in, entry, inflater);
    return unpack_chunk(inflater, entry);
}

struct ReadJob {
    ChunkDecoder decoder;
    GrdChunkIndexEntry entry;
    EventBatch events;
    ChunkCounts counts;
    const DetectorCalib* calib{nullptr};
    bool emit{false};
    void run() {
        events.clear_keep_capacity();
        counts = decode_columns(unpack_chunk(decoder, entry), emit ? &events : nullptr, calib);
        check_grd_format(counts.events == entry.event_count,
                         "GRD1 chunk decoded event count differs from header");
    }
};

inline void finalize_grd_file(std::ostream& out, GrdMetadata& meta) {
    meta.declared_events = meta.total_events;
    meta.declared_items = meta.total_items;
    meta.recovered_events = meta.total_events;
    meta.recovered_items = meta.total_items;
    meta.declared_min_hbf_id = meta.min_hbf_id;
    meta.declared_max_hbf_id = meta.max_hbf_id;
    meta.verified_chunks = meta.chunks.size();

    const auto idx_offset = static_cast<std::uint64_t>(out.tellp());
    std::vector<std::uint8_t> ibuf;
    ibuf.reserve(64 + meta.chunks.size() * 40);
    append_le<std::uint64_t>(ibuf, kGrdMagicIndex);
    append_le<std::uint64_t>(ibuf, static_cast<std::uint64_t>(meta.chunks.size()));
    for (const auto& c : meta.chunks) {
        append_le<std::uint64_t>(ibuf, c.chunk_file_offset);
        append_le<std::uint32_t>(ibuf, c.uncompressed_bytes);
        append_le<std::uint32_t>(ibuf, c.compressed_bytes);
        append_le<std::uint32_t>(ibuf, c.crc32);
        append_le<std::uint32_t>(ibuf, c.event_count);
        append_le<std::uint64_t>(ibuf, c.first_event_index);
        append_le<std::uint32_t>(ibuf, c.first_hbf_id);
        append_le<std::uint32_t>(ibuf, c.last_hbf_id);
    }

    const auto& ts = meta.trigger_summary;
    append_le<std::uint64_t>(ibuf, ts.reversed_hbf);
    append_le<std::uint64_t>(ibuf, ts.duplicate_hbf);
    append_le<std::uint64_t>(ibuf, ts.missing_hbf);
    append_le<std::uint64_t>(ibuf, ts.late_hbf);
    append_le<std::uint64_t>(ibuf, ts.trigger_words);
    append_le<std::uint64_t>(ibuf, ts.unmatched_meta_groups);
    append_le<std::uint64_t>(ibuf, ts.unmatched_trigger_words);
    append_le<std::uint64_t>(ibuf, ts.checked_data_words);
    append_le<std::uint64_t>(ibuf, ts.matched_empty_slices);
    append_le<std::uint64_t>(ibuf, ts.matched_multi_trigger_slices);

    std::uint32_t non_zero_st = 0;
    for (std::size_t i = 0; i < kTriggerStatusCount; ++i) {
        if (ts.status_counts[i] > 0) ++non_zero_st;
    }
    append_le<std::uint32_t>(ibuf, non_zero_st);
    for (std::size_t i = 0; i < kTriggerStatusCount; ++i) {
        if (ts.status_counts[i] > 0) {
            append_str(ibuf, trigger_status_name(static_cast<TriggerMatchStatus>(i)));
            append_le<std::uint64_t>(ibuf, ts.status_counts[i]);
        }
    }
    append_le<std::uint32_t>(ibuf, static_cast<std::uint32_t>(ts.trigger_window_flag_counts.size()));
    for (const auto& [fl, v] : ts.trigger_window_flag_counts) {
        ibuf.push_back(fl);
        append_le<std::uint64_t>(ibuf, v);
    }
    append_le<std::uint32_t>(ibuf, static_cast<std::uint32_t>(ts.observed_fems.size()));
    for (const auto& [fid, info] : ts.observed_fems) {
        append_le<std::uint32_t>(ibuf, fid);
        append_le<std::uint64_t>(ibuf, info.leading_hits);
        append_le<std::uint64_t>(ibuf, info.trailing_hits);
        ibuf.push_back(info.first_leading_channel ? 1u : 0u);
        append_le<std::uint16_t>(ibuf, info.first_leading_channel.value_or(0));
    }
    append_le<std::uint32_t>(ibuf, 0u); // reserved module count (always 0 in AMANEQ-only v2.0)

    {
        const auto& a = meta.acquisition;
        ibuf.push_back(static_cast<std::uint8_t>(
            (a.known ? 1 : 0) | (a.tap ? 2 : 0) | (a.sampled ? 4 : 0) |
            (a.sequenced ? 8 : 0) | (a.trigger ? 16 : 0) | (a.selected_hbf ? 32 : 0) |
            (a.hbf_order ? 64 : 0) | (a.full_hbf ? 128 : 0)));
        append_le<std::uint32_t>(ibuf, a.before);
        append_le<std::uint32_t>(ibuf, a.after);
        append_le<std::uint32_t>(ibuf, a.trigger ? a.trigger->fem_id : 0);
        append_le<std::uint16_t>(ibuf, a.trigger ? a.trigger->channel : 0);
        append_le<std::uint32_t>(ibuf, a.selected_hbf.value_or(0));
        append_le<std::uint64_t>(ibuf, a.gaps);
        append_le<std::uint32_t>(ibuf, compute_crc32(ibuf));
    }
    append_le<std::uint64_t>(ibuf, idx_offset);
    append_le<std::uint64_t>(ibuf, kGrdMagicEnd);
    out.write(reinterpret_cast<const char*>(ibuf.data()), static_cast<std::streamsize>(ibuf.size()));

    out.seekp(0);
    write_grd_file_header(out, meta);
    out.flush();
    check_io(bool(out), "failed finalizing GRD1 (.grd) file");
}

struct WriteJob {
    EventBatch events;
    ChunkEncoder encoder;
    std::vector<std::uint8_t> raw;
    ByteSpan payload;
    std::uint32_t crc{0};
    std::uint32_t first{0};
    std::uint32_t last{0};
    bool seen{false};
    void run() {
        encode_amaneq_batch_chunk_into(events, raw);
        crc = compute_crc32(raw);
        const ByteSpan comp = encoder.compress(raw);
        payload = (comp.size() < raw.size()) ? comp : ByteSpan(raw);
    }
};

class AmaneqWriter {
    std::ostream& out_;
    GrdMetadata& meta_;
    std::size_t limit_;
    std::size_t bytes_{12};
    std::size_t accounted_{0};
    EventBatch pending_;
    EventBatch overflow_;
    OrderedChunks<WriteJob> jobs_{chunk_jobs};
    bool seen_{false};
    std::uint32_t first_{0};
    std::uint32_t last_{0};

    void commit(WriteJob& j) {
        write_payload(out_, meta_, j.payload,
                      static_cast<std::uint32_t>(j.raw.size()), j.crc,
                      static_cast<std::uint32_t>(j.events.num_events()),
                      j.events.event_index.front(), j.first, j.last, j.seen);
        meta_.total_events += j.events.num_events();
        meta_.total_items += j.events.raw_hits.size();
        j.events.clear_keep_capacity();
    }
    void submit() {
        if (!pending_.num_events()) return;
        jobs_.push(
            [&](WriteJob& j) {
                std::swap(j.events, pending_);
                j.first = first_;
                j.last = last_;
                j.seen = seen_;
            },
            [&](WriteJob& j) { commit(j); });
        seen_ = false;
        first_ = last_ = 0;
        bytes_ = 12;
        accounted_ = 0;
    }

    static std::size_t cost(const EventBatch& batch, std::size_t i) {
        const auto nb = batch.event_boards(i).size();
        check_io(nb <= 65535, "GRD board count exceeds uint16");
        const auto add = split3::event_bytes + nb * 6 + batch.event_raw_hits(i).size() * 24;
        check_io(12 + add <= kMaxChunkUncompressed, "single GRD event exceeds 64 MiB");
        return add;
    }
    void account(const EventBatch& batch, std::size_t i, std::size_t add) {
        if (batch.has_heartbeat[i]) {
            const auto hb = batch.hbf_id[i];
            first_ = seen_ ? std::min(first_, hb) : hb;
            last_ = seen_ ? std::max(last_, hb) : hb;
            seen_ = true;
        }
        ++accounted_;
        bytes_ += add;
    }

public:
    AmaneqWriter(std::ostream& out, GrdMetadata& meta, std::size_t limit)
        : out_(out), meta_(meta), limit_(std::clamp<std::size_t>(limit, 1, 2048)) {}

    EventBatch& buffer() { return pending_; }
    void append(const EventBatch& src, std::size_t i) {
        const auto add = cost(src, i);
        if (bytes_ + add > split3::target) submit();
        copy_single_event(src, i, src.event_index[i], pending_);
        account(src, i, add);
        if (accounted_ >= limit_ || bytes_ >= split3::target) submit();
    }
    void accept() {
        const auto count = pending_.num_events();
        while (accounted_ < count && accounted_ < limit_ && bytes_ < split3::target) {
            const auto add = cost(pending_, accounted_);
            if (accounted_ && bytes_ + add > split3::target) break;
            account(pending_, accounted_, add);
        }
        const auto cut = accounted_;
        if (cut == count) {
            if (cut >= limit_ || bytes_ >= split3::target) submit();
            return;
        }
        std::swap(overflow_, pending_);
        for (auto i = cut; i < count; ++i) {
            copy_single_event(overflow_, i, overflow_.event_index[i], pending_);
        }
        std::swap(overflow_, pending_);
        event_columns(pending_, [&](auto& col) { col.resize(cut); });
        pending_.board_offsets.resize(cut + 1);
        pending_.boards.resize(pending_.board_offsets[cut]);
        pending_.raw_hits.resize(pending_.raw_hit_offsets[cut]);
        submit();
        for (std::size_t i = 0; i < overflow_.num_events(); ++i) append(overflow_, i);
        overflow_.clear_keep_capacity();
    }
    void flush() {
        submit();
        jobs_.finish([&](WriteJob& j) { commit(j); });
    }
};

struct GrdWriterImpl {
    AtomicOutputFile staging;
    std::vector<char> io_buf;
    std::ofstream out;
    GrdMetadata meta{};
    AmaneqWriter writer;
    bool finalized{false};

    GrdWriterImpl(const std::filesystem::path& output_path,
                  const GrdWriteOptions& opts,
                  const std::filesystem::path& source_input_path)
        : staging(output_path, opts.allow_overwrite, source_input_path),
          writer(out, meta, opts.events_per_chunk ? opts.events_per_chunk : 2048) {
        meta.format_version = 3;
        meta.compression_level = 3;
        staging.open_ofstream(out, io_buf);
        write_grd_file_header(out, meta);
    }
};

inline bool try_parse_grd_footer(std::istream& in,
                                 std::uint64_t file_size,
                                 GrdMetadata& meta,
                                 std::uint64_t& idx_offset_out,
                                 std::string& failure_reason_out) {
    idx_offset_out = 0;
    failure_reason_out.clear();
    if (file_size < kGrdHeaderSize + 32) {
        failure_reason_out = "missing_index_trailer";
        return false;
    }

    in.clear();
    in.seekg(static_cast<std::streamoff>(file_size - 16));
    if (!in) throw std::runtime_error("I/O error seeking GRD1 footer");
    std::array<std::uint8_t, 16> tail{};
    in.read(reinterpret_cast<char*>(tail.data()), 16);
    if (in.bad()) throw std::runtime_error("I/O error reading GRD1 footer");
    if (!in || read_le<std::uint64_t>(tail, 8) != kGrdMagicEnd) {
        failure_reason_out = "missing_index_trailer";
        return false;
    }

    const std::uint64_t idx_off = read_le<std::uint64_t>(tail, 0);
    if (idx_off < kGrdHeaderSize || idx_off > file_size - 32) {
        failure_reason_out = "invalid_index_offset";
        return false;
    }

    in.clear();
    in.seekg(static_cast<std::streamoff>(idx_off));
    if (in.bad()) throw std::runtime_error("I/O error seeking GRD1 index table");
    if (in.fail()) {
        failure_reason_out = "invalid_index_offset";
        return false;
    }

    std::array<std::uint8_t, 16> ihdr{};
    in.read(reinterpret_cast<char*>(ihdr.data()), 16);
    if (in.bad()) throw std::runtime_error("I/O error reading GRD1 index header");
    if (!in) {
        failure_reason_out = "truncated_index_trailer";
        return false;
    }
    if (read_le<std::uint64_t>(ihdr, 0) != kGrdMagicIndex) {
        failure_reason_out = "invalid_index_magic";
        return false;
    }

    const std::uint64_t nchunks = read_le<std::uint64_t>(ihdr, 8);
    const std::uint64_t idx_body_bytes = file_size - 16 - (idx_off + 16);
    const std::uint64_t max_chunks_in_body = idx_body_bytes / 40;
    const std::uint64_t max_chunks_in_data = (idx_off - kGrdHeaderSize) / kGrdChunkHeaderSize;
    if (nchunks > max_chunks_in_body || nchunks > max_chunks_in_data || nchunks > kMaxGrdChunks) {
        failure_reason_out = "truncated_index_entries";
        return false;
    }

    std::uint32_t crc_state = crc32_update(0xffffffffu, ihdr);
    std::vector<GrdChunkIndexEntry> parsed_chunks;
    parsed_chunks.reserve(std::min<std::size_t>(static_cast<std::size_t>(nchunks), 65536u));
    std::uint64_t expected_off = kGrdHeaderSize;
    std::uint64_t sum_events = 0;

    std::array<std::uint8_t, 40> ebuf{};
    for (std::uint64_t i = 0; i < nchunks; ++i) {
        in.read(reinterpret_cast<char*>(ebuf.data()), static_cast<std::streamsize>(ebuf.size()));
        if (in.bad()) throw std::runtime_error("I/O error reading GRD1 index entry");
        if (!in) {
            failure_reason_out = "truncated_index_entries";
            return false;
        }
        crc_state = crc32_update(crc_state, ebuf);
        const GrdChunkIndexEntry entry{
            read_le<std::uint64_t>(ebuf, 0),
            read_le<std::uint32_t>(ebuf, 8),
            read_le<std::uint32_t>(ebuf, 12),
            read_le<std::uint32_t>(ebuf, 16),
            read_le<std::uint32_t>(ebuf, 20),
            read_le<std::uint64_t>(ebuf, 24),
            read_le<std::uint32_t>(ebuf, 32),
            read_le<std::uint32_t>(ebuf, 36)};
        if (entry.chunk_file_offset != expected_off ||
            entry.uncompressed_bytes > kMaxChunkUncompressed ||
            entry.compressed_bytes > entry.uncompressed_bytes ||
            idx_off - expected_off < kGrdChunkHeaderSize ||
            entry.compressed_bytes > idx_off - expected_off - kGrdChunkHeaderSize) {
            failure_reason_out = "inconsistent_chunk_index_layout";
            return false;
        }
        expected_off += kGrdChunkHeaderSize + entry.compressed_bytes;
        sum_events += entry.event_count;
        parsed_chunks.push_back(entry);
    }
    if (expected_off != idx_off || sum_events != meta.declared_events) {
        failure_reason_out = "chunk_index_event_sum_mismatch";
        return false;
    }

    const std::uint64_t meta_bytes = idx_body_bytes - nchunks * 40;
    if (meta_bytes < 4 || meta_bytes > kMaxGrdFooterMetaBytes) {
        failure_reason_out = "corrupted_index_trailer";
        return false;
    }
    std::vector<std::uint8_t> ibuf(static_cast<std::size_t>(meta_bytes));
    in.read(reinterpret_cast<char*>(ibuf.data()), static_cast<std::streamsize>(ibuf.size()));
    if (in.bad()) throw std::runtime_error("I/O error reading GRD1 index table");
    if (!in) {
        failure_reason_out = "truncated_index_trailer";
        return false;
    }
    const std::uint32_t expected_crc =
        crc32_update(crc_state, ByteSpan(ibuf.data(), ibuf.size() - 4)) ^ 0xffffffffu;

    try {
        BinaryCursor cur(ibuf);

        TriggerAssociationSummary ts = meta.trigger_summary;
        {
            ts.reversed_hbf = cur.get_le<std::uint64_t>();
            ts.duplicate_hbf = cur.get_le<std::uint64_t>();
            ts.missing_hbf = cur.get_le<std::uint64_t>();
            ts.late_hbf = cur.get_le<std::uint64_t>();

            ts.trigger_words = cur.get_le<std::uint64_t>();
            ts.unmatched_meta_groups = cur.get_le<std::uint64_t>();
            ts.unmatched_trigger_words = cur.get_le<std::uint64_t>();
            ts.checked_data_words = cur.get_le<std::uint64_t>();
            ts.matched_empty_slices = cur.get_le<std::uint64_t>();
            ts.matched_multi_trigger_slices = cur.get_le<std::uint64_t>();

            const std::uint32_t nst = cur.get_le<std::uint32_t>();
            for (std::uint32_t i = 0; i < nst; ++i) {
                const std::string k = cur.get_str();
                const std::uint64_t v = cur.get_le<std::uint64_t>();
                TriggerMatchStatus st{};
                if (parse_trigger_status_name(k, st)) {
                    ts.status_counts[static_cast<std::size_t>(st)] = v;
                }
            }
            const std::uint32_t nwf = cur.get_le<std::uint32_t>();
            for (std::uint32_t i = 0; i < nwf; ++i) {
                const std::uint8_t fl = cur.get_u8();
                ts.trigger_window_flag_counts[fl] = cur.get_le<std::uint64_t>();
            }
            const std::uint32_t nfem = cur.get_le<std::uint32_t>();
            for (std::uint32_t i = 0; i < nfem; ++i) {
                const std::uint32_t fid = cur.get_le<std::uint32_t>();
                ObservedFemInfo info{};
                info.leading_hits = cur.get_le<std::uint64_t>();
                info.trailing_hits = cur.get_le<std::uint64_t>();
                const std::uint8_t has_ch = cur.get_u8();
                const std::uint16_t ch0 = cur.get_le<std::uint16_t>();
                if (has_ch != 0) info.first_leading_channel = ch0;
                ts.observed_fems[fid] = info;
            }
            const std::uint32_t nmod = cur.get_le<std::uint32_t>();
            check_grd_format(nmod == 0, "unexpected non-AMANEQ module summary in GRD1 footer");
        }
        {
            AcquisitionMetadata a;
            const auto flags = cur.get_u8();
            a.hbf_order = (flags & 64) != 0;
            a.full_hbf = (flags & 128) != 0;
            a.known = (flags & 1) != 0;
            a.tap = (flags & 2) != 0;
            a.sampled = (flags & 4) != 0;
            a.sequenced = (flags & 8) != 0;
            a.before = cur.get_le<std::uint32_t>();
            a.after = cur.get_le<std::uint32_t>();
            const auto fem = cur.get_le<std::uint32_t>();
            const auto channel = cur.get_le<std::uint16_t>();
            if (flags & 16) a.trigger = FullHardwareTrigger{fem, channel};
            const auto hbf = cur.get_le<std::uint32_t>();
            if (flags & 32) a.selected_hbf = hbf;
            a.gaps = cur.get_le<std::uint64_t>();
            check_grd_format(cur.get_le<std::uint32_t>() == expected_crc && cur.empty(),
                             "invalid GRD index CRC");
            meta.acquisition = a;
        }
        if (!cur.empty()) {
            failure_reason_out = "trailing_bytes_in_index_trailer";
            return false;
        }

        meta.chunks = std::move(parsed_chunks);
        meta.trigger_summary = std::move(ts);
        idx_offset_out = idx_off;
        return true;
    } catch (const GrdCorruptError&) {
        failure_reason_out = "corrupted_index_trailer";
        return false;
    }
}

inline GrdMetadata scan_or_stream_grd_single_pass(const std::filesystem::path& grd_path,
                                                  std::size_t micro_batch_events,
                                                  const std::function<void(EventBatch&)>& on_batch,
                                                  const DetectorCalib* calib,
                                                  bool allow_truncated_recovery,
                                                  bool emit_batches) {
    if (micro_batch_events == 0) micro_batch_events = 2048;

    std::vector<char> in_io_buf(256 * 1024);
    std::ifstream in;
    in.rdbuf()->pubsetbuf(in_io_buf.data(), static_cast<std::streamsize>(in_io_buf.size()));
    in.open(grd_path, std::ios::binary | std::ios::ate);
    check_io(bool(in), "cannot open .grd file: " + grd_path.string());
    const auto file_size = static_cast<std::uint64_t>(in.tellg());
    check_io(file_size >= kGrdHeaderSize, "file too small for GRD1 header: " + grd_path.string());

    in.seekg(0);
    std::array<std::uint8_t, kGrdHeaderSize> hdr_buf{};
    in.read(reinterpret_cast<char*>(hdr_buf.data()), static_cast<std::streamsize>(hdr_buf.size()));
    if (in.bad()) throw std::runtime_error("I/O error reading GRD1 header: " + grd_path.string());
    check_io(bool(in), "short GRD1 header: " + grd_path.string());

    GrdMetadata meta = parse_grd_file_header(hdr_buf);
    meta.file_bytes = file_size;

    std::uint64_t idx_off = 0;
    std::string footer_err;
    const bool footer_ok = try_parse_grd_footer(in, file_size, meta, idx_off, footer_err);

    if (!footer_ok && !allow_truncated_recovery) {
        throw std::runtime_error("incomplete or corrupted GRD1 index trailer (" + footer_err +
                                 ") in " + grd_path.string());
    }

    if (!footer_ok && meta.declared_events == 0 && meta.declared_items == 0 && file_size > kGrdHeaderSize) {
        meta.declared_counts_known = false;
    }

    ChunkDecoder inflater;
    EventBatch batch;
    EventBatch chunk_batch;
    auto reset_prov = [&]() {
        batch.provenance.run = meta.run;
        batch.provenance.start_unixtime = meta.start_unixtime;
        batch.provenance.run_comment = meta.run_comment;
        batch.provenance.source_identifier = grd_path.filename().string();
        if (calib) batch.provenance.calib_id = calib->calib_id;
    };
    if (emit_batches) reset_prov();

    auto deliver = [&](EventBatch& src) {
        if (!emit_batches || !src.num_events()) return;
        auto emit = [&] {
            reset_prov();
            batch.provenance.stats.input_events = batch.num_events();
            batch.provenance.stats.total_raw_hits = batch.raw_hits.size();
            if (on_batch) on_batch(batch);
            batch.clear_keep_capacity();
        };
        if (src.num_events() <= micro_batch_events) {
            std::swap(batch, src);
            emit();
            std::swap(batch, src);
        } else {
            for (std::size_t i = 0; i < src.num_events(); ++i) {
                copy_single_event(src, i, src.event_index[i], batch);
                if (batch.num_events() >= micro_batch_events) emit();
            }
            if (batch.num_events()) emit();
        }
    };

    in.clear();
    in.seekg(kGrdHeaderSize);
    if (footer_ok && (!allow_truncated_recovery || !emit_batches)) {
        try {
            OrderedChunks<ReadJob> jobs(chunk_jobs);
            std::uint64_t pos = kGrdHeaderSize, events = 0, hits = 0;
            bool seen = false;
            auto consume = [&](ReadJob& job) {
                const auto& v = job.counts;
                if (v.seen) {
                    meta.min_hbf_id = seen ? std::min(meta.min_hbf_id, v.low) : v.low;
                    meta.max_hbf_id = seen ? std::max(meta.max_hbf_id, v.high) : v.high;
                    seen = true;
                }
                events += v.events;
                hits += v.hits;
                ++meta.verified_chunks;
                deliver(job.events);
            };
            for (const auto& c : meta.chunks) {
                check_grd_format(c.chunk_file_offset == pos, "non-contiguous GRD1 index");
                jobs.push(
                    [&](ReadJob& job) {
                        job.entry = c;
                        job.calib = calib;
                        job.emit = emit_batches;
                        read_chunk(in, c, job.decoder, true);
                    },
                    consume);
                pos += kGrdChunkHeaderSize + c.compressed_bytes;
            }
            jobs.finish(consume);
            check_grd_format(pos == idx_off && events == meta.total_events && hits == meta.total_items,
                             "GRD1 chunk totals disagree with header");
            meta.has_hbf_range = seen;
            meta.index_complete = true;
            meta.integrity = GrdIntegrityStatus::Intact;
            return meta;
        } catch (const GrdCorruptError&) {
            if (!allow_truncated_recovery || emit_batches) throw;
            in.clear();
            in.seekg(kGrdHeaderSize);
        }
    }

    // Salvage / diagnostic full-scan mode: walk contiguous verified chunks from offset 384.
    const std::uint64_t walk_limit = footer_ok ? idx_off : file_size;
    std::uint64_t pos = kGrdHeaderSize;
    std::size_t chunk_idx = 0;
    std::vector<GrdChunkIndexEntry> verified_entries;
    std::uint64_t rec_events = 0;
    std::uint64_t rec_items = 0;
    bool seen_hbf = false;
    std::uint32_t rec_min_hbf = 0;
    std::uint32_t rec_max_hbf = 0;

    GrdIntegrityStatus stop_status = footer_ok ? GrdIntegrityStatus::Intact : GrdIntegrityStatus::MissingIndexOnly;
    std::string stop_reason = footer_ok ? std::string{} : footer_err;
    std::optional<std::uint64_t> stop_offset{};

    while (pos <= walk_limit) {
        if (pos == walk_limit) {
            if (!footer_ok) {
                if (meta.declared_counts_known && rec_events < meta.declared_events) {
                    stop_status = GrdIntegrityStatus::TruncatedChunkPayload;
                    stop_reason = "truncated_before_declared_end";
                } else {
                    stop_status = GrdIntegrityStatus::MissingIndexOnly;
                    stop_reason = "missing_index_trailer";
                }
                stop_offset = pos;
            }
            break;
        }

        const std::uint64_t rem = walk_limit - pos;
        std::array<std::uint8_t, kGrdChunkHeaderSize> chdr{};
        const auto to_peek = static_cast<std::size_t>(std::min<std::uint64_t>(rem, kGrdChunkHeaderSize));
        in.read(reinterpret_cast<char*>(chdr.data()), static_cast<std::streamsize>(to_peek));
        if (in.bad()) throw std::runtime_error("I/O error reading GRD1 chunk header");
        const auto got_hdr = static_cast<std::size_t>(in.gcount());

        static constexpr char kIdxMagicBytes[8] = {'G', 'R', 'D', '1', 'I', 'D', 'X', '1'};
        static constexpr char kChkMagicBytes[8] = {'G', 'R', 'D', '1', 'C', 'H', 'N', 'K'};
        if (!footer_ok && got_hdr > 0 &&
            std::memcmp(chdr.data(), kIdxMagicBytes, std::min<std::size_t>(got_hdr, 8)) == 0) {
            if (!meta.declared_counts_known || rec_events == meta.declared_events) {
                stop_status = GrdIntegrityStatus::MissingIndexOnly;
                stop_reason = "truncated_index_trailer";
            } else {
                stop_status = GrdIntegrityStatus::CorruptedChunk;
                stop_reason = "event_count_mismatch_at_index";
            }
            stop_offset = pos;
            break;
        }

        if (got_hdr < 8) {
            if (got_hdr > 0 && std::memcmp(chdr.data(), kChkMagicBytes, got_hdr) == 0) {
                stop_status = GrdIntegrityStatus::TruncatedChunkPayload;
                stop_reason = "truncated_chunk_header";
            } else {
                stop_status = GrdIntegrityStatus::CorruptedChunk;
                stop_reason = "invalid_chunk_magic";
            }
            stop_offset = pos;
            break;
        }

        if (read_le<std::uint64_t>(chdr, 0) != kGrdMagicChunk) {
            stop_status = GrdIntegrityStatus::CorruptedChunk;
            stop_reason = "invalid_chunk_magic";
            stop_offset = pos;
            break;
        }

        if (got_hdr < kGrdChunkHeaderSize) {
            stop_status = GrdIntegrityStatus::TruncatedChunkPayload;
            stop_reason = "truncated_chunk_header";
            stop_offset = pos;
            break;
        }

        const std::uint32_t raw_len = read_le<std::uint32_t>(chdr, 8);
        const std::uint32_t comp_len = read_le<std::uint32_t>(chdr, 12);
        const std::uint32_t crc = read_le<std::uint32_t>(chdr, 16);
        const std::uint32_t ev_cnt = read_le<std::uint32_t>(chdr, 20);
        const std::uint32_t fhbf = read_le<std::uint32_t>(chdr, 24);
        const std::uint32_t lhbf = read_le<std::uint32_t>(chdr, 28);

        if (raw_len > kMaxChunkUncompressed || comp_len > raw_len) {
            stop_status = GrdIntegrityStatus::CorruptedChunk;
            stop_reason = "corrupted_chunk_header";
            stop_offset = pos;
            break;
        }
        if (footer_ok && chunk_idx < meta.chunks.size()) {
            const auto& fc = meta.chunks[chunk_idx];
            if (fc.chunk_file_offset != pos || fc.uncompressed_bytes != raw_len ||
                fc.compressed_bytes != comp_len || fc.crc32 != crc || fc.event_count != ev_cnt) {
                stop_status = GrdIntegrityStatus::CorruptedChunk;
                stop_reason = "chunk_index_header_mismatch";
                stop_offset = pos;
                break;
            }
        }
        if (pos + kGrdChunkHeaderSize + comp_len > walk_limit) {
            stop_status = GrdIntegrityStatus::TruncatedChunkPayload;
            stop_reason = "truncated_chunk_payload";
            stop_offset = pos;
            break;
        }

        GrdChunkIndexEntry entry{pos, raw_len, comp_len, crc, ev_cnt, rec_events, fhbf, lhbf};
        ChunkCounts v{};
        try {
            read_chunk_payload(in, inflater, comp_len);
            const ByteSpan raw = unpack_chunk(inflater, entry);
            chunk_batch.clear_keep_capacity();
            v = decode_columns(raw, emit_batches ? &chunk_batch : nullptr, calib);
            check_grd_format(v.events == ev_cnt, "GRD1 decoded event count differs from header");
        } catch (const GrdCorruptError&) {
            stop_status = GrdIntegrityStatus::CorruptedChunk;
            stop_reason = "chunk_crc_or_decode_error";
            stop_offset = pos;
            break;
        }

        rec_events += v.events;
        rec_items += v.hits;
        if (v.seen) {
            rec_min_hbf = seen_hbf ? std::min(rec_min_hbf, v.low) : v.low;
            rec_max_hbf = seen_hbf ? std::max(rec_max_hbf, v.high) : v.high;
            seen_hbf = true;
        }
        verified_entries.push_back(entry);
        pos += kGrdChunkHeaderSize + comp_len;
        ++chunk_idx;
        deliver(chunk_batch);
    }

    meta.verified_chunks = verified_entries.size();
    meta.recovered_events = rec_events;
    meta.recovered_items = rec_items;

    if (stop_status != GrdIntegrityStatus::Intact) {
        meta.index_complete = false;
        meta.integrity = stop_status;
        meta.salvage_reason = stop_reason;
        meta.first_unreadable_offset = stop_offset;
        meta.chunks = std::move(verified_entries);
        meta.total_events = rec_events;
        meta.total_items = rec_items;
        meta.has_hbf_range = seen_hbf;
        meta.min_hbf_id = seen_hbf ? rec_min_hbf : 0;
        meta.max_hbf_id = seen_hbf ? rec_max_hbf : 0;
    } else {
        meta.index_complete = true;
        meta.integrity = GrdIntegrityStatus::Intact;
    }

    return meta;
}

} // namespace detail::storage

#ifndef GR_STORAGE_DETAIL_ONLY

GR_DETAIL_DEF AcquisitionMetadata describe_acquisition(const EventBuilderOptions& opts) {
    AcquisitionMetadata a;
    a.known = true;
    a.hbf_order = opts.hbf_order || (opts.calib && opts.calib->hbf_order);
    a.full_hbf = opts.full_hbf || (opts.calib && opts.calib->full_hbf);
    a.before = static_cast<std::uint32_t>(opts.before_ticks_4ns);
    a.after = static_cast<std::uint32_t>(opts.after_ticks_4ns);
    a.trigger = opts.full_hw_trigger;
    if (!a.trigger && opts.calib) a.trigger = opts.calib->full_hw_trigger;
    return a;
}

GR_DETAIL_DEF const char* grd_integrity_status_name(GrdIntegrityStatus s) noexcept {
    switch (s) {
    case GrdIntegrityStatus::Intact: return "intact";
    case GrdIntegrityStatus::MissingIndexOnly: return "missing_index_trailer";
    case GrdIntegrityStatus::TruncatedChunkPayload: return "truncated_chunk_payload";
    case GrdIntegrityStatus::CorruptedChunk: return "corrupted_chunk";
    }
    return "unknown";
}

GR_DETAIL_DEF void verify_output_path_safety(const std::filesystem::path& output_path,
                                             const std::filesystem::path& input_path,
                                             bool allow_overwrite) {
    detail::storage::check_io(!output_path.empty(), "output path must not be empty");

    std::error_code ec;
    const std::filesystem::file_status out_sym_st = std::filesystem::symlink_status(output_path, ec);
    if (ec && out_sym_st.type() != std::filesystem::file_type::not_found) {
        throw std::runtime_error("cannot inspect output path '" + output_path.string() + "': " + ec.message());
    }
    if (std::filesystem::is_symlink(out_sym_st)) {
        throw std::runtime_error("refusing to write to symbolic link output path: " + output_path.string());
    }

    const bool out_exists = (out_sym_st.type() != std::filesystem::file_type::not_found);
    if (out_exists && std::filesystem::is_directory(out_sym_st)) {
        throw std::runtime_error("output path is an existing directory: " + output_path.string());
    }

    if (!input_path.empty() && out_exists) {
        std::error_code eq_ec;
        const bool same = std::filesystem::equivalent(input_path, output_path, eq_ec);
        if (eq_ec || same) {
            throw std::runtime_error(
                "refusing to overwrite input file '" + input_path.string() +
                "' with output '" + output_path.string() + "'");
        }
    }

    if (out_exists && !allow_overwrite) {
        throw std::runtime_error("refusing to overwrite existing output file: " + output_path.string() +
                                 " (pass --force to overwrite)");
    }
}

GR_DETAIL_DEF AtomicOutputFile::AtomicOutputFile(const std::filesystem::path& final_path,
                                                 bool allow_overwrite,
                                                 const std::filesystem::path& input_path)
    : final_path_(final_path),
      input_path_(input_path),
      allow_overwrite_(allow_overwrite) {
    verify_output_path_safety(final_path_, input_path_, allow_overwrite_);

    std::filesystem::path dir = final_path_.parent_path();
    if (!dir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (ec || !std::filesystem::is_directory(dir, ec)) {
            throw std::runtime_error("cannot create output directory: " + dir.string());
        }
    } else {
        dir = ".";
    }

    const std::string stem = final_path_.stem().string();
    const std::string ext = final_path_.extension().string();
    const long pid = static_cast<long>(::getpid());

    for (int attempt = 0; attempt < 64; ++attempt) {
        std::ostringstream name;
        name << ".grtmp." << (stem.empty() ? "out" : stem)
             << '.' << pid
             << '.' << std::hex << std::setw(16) << std::setfill('0') << detail::storage::next_temp_nonce()
             << std::dec << ext;
        const std::filesystem::path cand = dir / name.str();
        const int fd = ::open(cand.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0666);
        if (fd >= 0) {
            fd_ = fd;
            temp_path_ = cand;
            temp_exists_ = true;
            return;
        }
        if (errno != EEXIST) {
            throw std::runtime_error("cannot create temporary output file in '" + dir.string() +
                                     "': " + std::strerror(errno));
        }
    }
    throw std::runtime_error("exhausted temporary filename attempts in: " + dir.string());
}

GR_DETAIL_DEF AtomicOutputFile::~AtomicOutputFile() {
    abort();
}

GR_DETAIL_DEF void AtomicOutputFile::open_ofstream(std::ofstream& out,
                                                   std::vector<char>& io_buf,
                                                   std::size_t buf_bytes) {
    detail::storage::check_io(temp_exists_ && !committed_, "AtomicOutputFile::open_ofstream called in invalid state");
    close_descriptor_keep_temp();
    if (buf_bytes > 0) {
        io_buf.resize(buf_bytes);
        out.rdbuf()->pubsetbuf(io_buf.data(), static_cast<std::streamsize>(io_buf.size()));
    }
    out.open(temp_path_, std::ios::binary | std::ios::trunc);
    detail::storage::check_io(bool(out), "cannot open temporary staging file: " + temp_path_.string());
}

GR_DETAIL_DEF void AtomicOutputFile::close_descriptor_keep_temp() noexcept {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

GR_DETAIL_DEF void AtomicOutputFile::commit_ofstream(std::ofstream& out) {
    detail::storage::check_io(out.is_open(), "AtomicOutputFile::commit_ofstream requires open stream");
    out.flush();
    detail::storage::check_io(bool(out), "I/O error flushing temporary output file: " + temp_path_.string());
    out.close();
    detail::storage::check_io(!out.fail(), "I/O error closing temporary output file: " + temp_path_.string());
    commit();
}

GR_DETAIL_DEF void AtomicOutputFile::commit() {
    detail::storage::check_io(temp_exists_ && !committed_, "AtomicOutputFile::commit() called in invalid state");
    close_descriptor_keep_temp();

    verify_output_path_safety(final_path_, input_path_, true);

    if (allow_overwrite_) {
        if (::rename(temp_path_.c_str(), final_path_.c_str()) != 0) {
            throw std::runtime_error("failed committing output '" + final_path_.string() +
                                     "': " + std::strerror(errno));
        }
        committed_ = true;
        temp_exists_ = false;
        return;
    }

    long rc = -1;
#ifdef SYS_renameat2
    rc = ::syscall(SYS_renameat2, AT_FDCWD, temp_path_.c_str(),
                   AT_FDCWD, final_path_.c_str(), (1u << 0));
#else
    errno = ENOSYS;
#endif
    if (rc == 0) {
        committed_ = true;
        temp_exists_ = false;
        return;
    }
    if (errno == EEXIST) {
        throw std::runtime_error("refusing to overwrite existing output file: " + final_path_.string() +
                                 " (pass --force to overwrite)");
    }
    if (errno == ENOSYS || errno == EINVAL || errno == EOPNOTSUPP) {
        if (::link(temp_path_.c_str(), final_path_.c_str()) == 0) {
            committed_ = true;
            if (::unlink(temp_path_.c_str()) != 0) {
                std::fprintf(stderr,
                             "[WARN] committed output '%s', but failed removing temporary file '%s': %s\n",
                             final_path_.c_str(), temp_path_.c_str(), std::strerror(errno));
            }
            temp_exists_ = false;
            return;
        }
        if (errno == EEXIST) {
            throw std::runtime_error("refusing to overwrite existing output file: " + final_path_.string() +
                                     " (pass --force to overwrite)");
        }
        if (errno == EPERM || errno == EOPNOTSUPP) {
            throw std::runtime_error(
                "atomic no-overwrite commit is not supported on this filesystem for '" +
                final_path_.string() + "': " + std::strerror(errno) +
                " (pass --force or write to a POSIX filesystem)");
        }
    }
    throw std::runtime_error("failed committing output '" + final_path_.string() +
                             "': " + std::strerror(errno));
}

GR_DETAIL_DEF void AtomicOutputFile::abort() noexcept {
    close_descriptor_keep_temp();
    if (temp_exists_ && !committed_) {
        (void)::unlink(temp_path_.c_str());
        temp_exists_ = false;
    }
}

GR_DETAIL_DEF GrdWriter::GrdWriter(const std::filesystem::path& output_grd_path,
                                   GrdWriteOptions opts,
                                   const std::filesystem::path& source_input_path)
    : impl_(std::make_shared<detail::storage::GrdWriterImpl>(output_grd_path, opts, source_input_path)) {}

GR_DETAIL_DEF GrdWriter::~GrdWriter() = default;

GR_DETAIL_DEF void GrdWriter::set_run_metadata(std::uint64_t run,
                                               std::uint64_t start_unixtime,
                                               const std::string& run_comment) {
    auto& st = *static_cast<detail::storage::GrdWriterImpl*>(impl_.get());
    st.meta.run = run;
    st.meta.start_unixtime = start_unixtime;
    st.meta.run_comment = run_comment;
}

GR_DETAIL_DEF void GrdWriter::set_acquisition(const AcquisitionMetadata& acq) {
    auto& st = *static_cast<detail::storage::GrdWriterImpl*>(impl_.get());
    st.meta.acquisition = acq;
}

GR_DETAIL_DEF void GrdWriter::set_trigger_summary(const TriggerAssociationSummary& sum) {
    auto& st = *static_cast<detail::storage::GrdWriterImpl*>(impl_.get());
    st.meta.total_meta_frames = sum.meta_frames;
    st.meta.dropped_empty_meta_frames = sum.empty_meta_records;
    st.meta.slice_frames = sum.slice_frames;
    st.meta.full_timeframes = sum.full_timeframes;
    st.meta.total_hbf_frames = sum.total_hbf_frames;
    st.meta.total_throttling_words = sum.raw_throttling_words;
    st.meta.raw_leading_words = sum.raw_leading_words;
    st.meta.raw_trailing_words = sum.raw_trailing_words;
    st.meta.trigger_summary = sum;
}

GR_DETAIL_DEF void GrdWriter::set_flags(std::uint8_t flags) noexcept {
    auto& st = *static_cast<detail::storage::GrdWriterImpl*>(impl_.get());
    st.meta.flags = flags;
}

GR_DETAIL_DEF void GrdWriter::write_batch(const EventBatch& batch) {
    auto& st = *static_cast<detail::storage::GrdWriterImpl*>(impl_.get());
    detail::storage::check_io(!st.finalized, "GrdWriter::write_batch called after finalize()");
    for (std::size_t i = 0; i < batch.num_events(); ++i) {
        st.writer.append(batch, i);
    }
}

GR_DETAIL_DEF GrdMetadata GrdWriter::finalize() {
    auto& st = *static_cast<detail::storage::GrdWriterImpl*>(impl_.get());
    detail::storage::check_io(!st.finalized, "GrdWriter::finalize called twice");
    st.writer.flush();
    detail::storage::finalize_grd_file(st.out, st.meta);
    st.staging.commit_ofstream(st.out);
    st.finalized = true;
    st.meta.file_bytes = std::filesystem::file_size(st.staging.final_path());
    return st.meta;
}

GR_DETAIL_DEF void set_grd_jobs(unsigned jobs) {
#if defined(GR_ENABLE_THREADS)
    if (!jobs || jobs > 8) throw std::invalid_argument("GRD jobs must be 1..8");
#else
    if (jobs != 1) throw std::invalid_argument("parallel GRD requires gr::core");
#endif
    detail::storage::chunk_jobs = jobs;
}

GR_DETAIL_DEF unsigned get_grd_jobs() noexcept {
    return detail::storage::chunk_jobs;
}

GR_DETAIL_DEF bool is_grd_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::array<std::uint8_t, 8> buf{};
    in.read(reinterpret_cast<char*>(buf.data()), 8);
    return in.gcount() == 8 && read_le<std::uint64_t>(buf, 0) == detail::storage::kGrdMagicHeader;
}

GR_DETAIL_DEF ContainerMetadata stream_records_auto(const std::filesystem::path& input_path,
                                                    const TopLevelStreamReader::Callback& on_record,
                                                    ReaderOptions reader_opts,
                                                    bool allow_truncated_recovery) {
    std::ifstream probe(input_path, std::ios::binary);
    detail::storage::check_io(bool(probe), "cannot open input: " + input_path.string());
    std::array<std::uint8_t, 8> magic_buf{};
    probe.read(reinterpret_cast<char*>(magic_buf.data()), 8);
    const std::uint64_t top_magic = (probe.gcount() == 8) ? read_le<std::uint64_t>(magic_buf, 0) : 0;
    detail::storage::check_io(top_magic != detail::storage::kGrdMagicHeader,
                              "cannot pass a .grd event container to raw NestDAQ frame reader stream_records_auto()");
    const bool is_grraw = (top_magic == detail::storage::kMagicRawTap);
    probe.close();

    if (is_grraw) {
        std::vector<char> io_buf(256 * 1024);
        std::ifstream in;
        in.rdbuf()->pubsetbuf(io_buf.data(), static_cast<std::streamsize>(io_buf.size()));
        in.open(input_path, std::ios::binary);
        detail::storage::check_io(bool(in), "cannot open .grraw input: " + input_path.string());
        std::array<std::uint8_t, 16> fhdr{};
        in.read(reinterpret_cast<char*>(fhdr.data()), 16);
        if (in.bad()) throw std::runtime_error("I/O error reading .grraw header");
        detail::storage::check_io(bool(in), "short .grraw header");

        ContainerMetadata tap_meta{};
        tap_meta.is_raw_tap = true;
        tap_meta.is_sampled_tap = (fhdr[8] != 0);
        tap_meta.acquisition.tap = true;
        tap_meta.acquisition.sampled = tap_meta.is_sampled_tap;

        const bool wrap_envelope = (reader_opts.envelope != EnvelopePolicy::RawFramesNoEnvelope);
        ReaderOptions inner_ropts = reader_opts;
        if (wrap_envelope) inner_ropts.envelope = EnvelopePolicy::RawFramesNoEnvelope;
        TopLevelStreamReader reader(inner_ropts);
        bool emitted_filesnk = false;
        std::vector<std::uint8_t> part;

        std::uint64_t last_off = 16;
        while (in.peek() != EOF) {
            if (in.bad()) throw FormatException(ErrorCode::IoError, last_off, "I/O error reading .grraw stream");
            const auto msg_off = static_cast<std::uint64_t>(in.tellg());
            last_off = msg_off;
            std::array<std::uint8_t, 32> mhdr{};
            in.read(reinterpret_cast<char*>(mhdr.data()), 32);
            if (in.bad()) throw FormatException(ErrorCode::IoError, msg_off, "I/O error reading .grraw message header");
            if (!in) {
                if (allow_truncated_recovery) {
                    tap_meta.index_complete = false;
                    tap_meta.salvaged = true;
                    tap_meta.integrity = GrdIntegrityStatus::TruncatedChunkPayload;
                    tap_meta.salvage_reason = "truncated_grraw_message_header";
                    tap_meta.truncation_warning_offset = msg_off;
                    break;
                }
                throw std::runtime_error("truncated .grraw message header at offset " + std::to_string(msg_off));
            }
            const std::uint64_t mrun = read_le<std::uint64_t>(mhdr, 16);
            const std::uint32_t gaps = read_le<std::uint32_t>(mhdr, 24);
            const std::uint32_t nparts = read_le<std::uint32_t>(mhdr, 28);
            if (nparts > detail::storage::kMaxRawTapParts) {
                throw std::runtime_error(".grraw message part count exceeds safety limit");
            }
            if (tap_meta.run && mrun && mrun != UINT64_MAX && tap_meta.run != mrun) {
                throw std::runtime_error("multiple runs in .grraw; rotate capture on run changes");
            }
            if (gaps && tap_meta.tap_messages) {
                reader.finish();
                reader.reset();
                if (wrap_envelope) {
                    for (bool trailer : {true, false}) {
                        const auto env = detail::storage::synth_envelope_v1(trailer, tap_meta.run);
                        TopLevelStreamReader split(ReaderOptions{EnvelopePolicy::RawFramesNoEnvelope, true});
                        split.feed(env, on_record);
                    }
                }
            }
            if (mrun != 0 && mrun != 0xffffffffffffffffull && tap_meta.run == 0) {
                tap_meta.run = mrun;
            }
            if (wrap_envelope && !emitted_filesnk) {
                const auto fs_rec = detail::storage::synth_envelope_v1(false, tap_meta.run);
                TopLevelStreamReader env_rdr(ReaderOptions{EnvelopePolicy::RawFramesNoEnvelope, true});
                env_rdr.feed(fs_rec, on_record);
                emitted_filesnk = true;
            }
            tap_meta.acquisition.sequenced |= (read_le<std::uint64_t>(mhdr, 8) != 0);
            tap_meta.acquisition.gaps += gaps;
            tap_meta.tap_sequence_gaps += gaps;
            tap_meta.tap_messages += 1;

            bool part_truncated = false;
            std::uint64_t msg_bytes = 0;
            for (std::uint32_t p = 0; p < nparts; ++p) {
                std::array<std::uint8_t, 4> plen_buf{};
                in.read(reinterpret_cast<char*>(plen_buf.data()), 4);
                if (in.bad()) throw FormatException(ErrorCode::IoError, msg_off, "I/O error reading .grraw part length");
                if (!in) { part_truncated = true; break; }
                const std::uint32_t plen = read_le<std::uint32_t>(plen_buf, 0);
                if (plen > detail::storage::kMaxChunkUncompressed ||
                    msg_bytes > detail::storage::kMaxRawTapMessageBytes - plen) {
                    throw std::runtime_error(".grraw message/part exceeds safety length cap");
                }
                msg_bytes += plen;
                part.resize(plen);
                in.read(reinterpret_cast<char*>(part.data()), static_cast<std::streamsize>(plen));
                if (in.bad()) throw FormatException(ErrorCode::IoError, msg_off, "I/O error reading .grraw part payload");
                if (!in) { part_truncated = true; break; }
                ++tap_meta.tap_parts;
                tap_meta.original_bytes += plen;
                reader.feed(part, on_record);
            }
            if (part_truncated) {
                if (allow_truncated_recovery) {
                    tap_meta.index_complete = false;
                    tap_meta.salvaged = true;
                    tap_meta.integrity = GrdIntegrityStatus::TruncatedChunkPayload;
                    tap_meta.salvage_reason = "truncated_grraw_part_payload";
                    tap_meta.truncation_warning_offset = msg_off;
                    break;
                }
                throw std::runtime_error("truncated .grraw part payload at offset " + std::to_string(msg_off));
            }
        }
        if (!tap_meta.salvaged && (in.bad() || (in.fail() && !in.eof()))) {
            throw FormatException(ErrorCode::IoError, last_off, "I/O error reading .grraw stream");
        }

        try {
            reader.finish();
        } catch (const FormatException&) {
            if (!allow_truncated_recovery) throw;
            tap_meta.index_complete = false;
            tap_meta.salvaged = true;
            tap_meta.integrity = GrdIntegrityStatus::TruncatedChunkPayload;
            tap_meta.salvage_reason = "truncated_grraw_nested_record";
            tap_meta.truncation_warning_offset = reader.bytes_consumed();
        }

        if (wrap_envelope) {
            TopLevelStreamReader env_rdr(ReaderOptions{EnvelopePolicy::RawFramesNoEnvelope, true});
            if (!emitted_filesnk) {
                const auto fs_rec = detail::storage::synth_envelope_v1(false, tap_meta.run);
                env_rdr.feed(fs_rec, on_record);
            }
            if (tap_meta.index_complete) {
                const auto trl_rec = detail::storage::synth_envelope_v1(true, tap_meta.run);
                env_rdr.feed(trl_rec, on_record);
            }
        }
        return tap_meta;
    }

    ContainerMetadata raw_meta{};
    if (!allow_truncated_recovery) {
        read_record_file(
            input_path,
            [&](const RecordView& r) {
                raw_meta.original_bytes += r.raw_bytes.size();
                if (r.header.kind == RecordKind::FileSinkHeaderV1 ||
                    r.header.kind == RecordKind::FileSinkHeaderV0) {
                    raw_meta.run = read_le<std::uint64_t>(r.raw_bytes, 24);
                    if (r.raw_bytes.size() >= 40) {
                        raw_meta.start_unixtime = read_le<std::uint64_t>(r.raw_bytes, 32);
                    }
                }
                on_record(r);
            },
            reader_opts);
        return raw_meta;
    }

    std::ifstream in;
    in.rdbuf()->pubsetbuf(nullptr, 0);
    in.open(input_path, std::ios::binary);
    detail::storage::check_io(bool(in), "cannot open input file: " + input_path.string());

    TopLevelStreamReader reader(reader_opts);
    std::vector<std::uint8_t> buf(1024 * 1024);
    try {
        while (in) {
            in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
            if (in.bad()) throw std::runtime_error("I/O error reading " + input_path.string());
            const auto got = static_cast<std::size_t>(in.gcount());
            if (got > 0) {
                reader.feed(ByteSpan(buf.data(), got), [&](const RecordView& r) {
                    raw_meta.original_bytes += r.raw_bytes.size();
                    if (r.header.kind == RecordKind::FileSinkHeaderV1 ||
                        r.header.kind == RecordKind::FileSinkHeaderV0) {
                        raw_meta.run = read_le<std::uint64_t>(r.raw_bytes, 24);
                        if (r.raw_bytes.size() >= 40) {
                            raw_meta.start_unixtime = read_le<std::uint64_t>(r.raw_bytes, 32);
                        }
                    }
                    on_record(r);
                });
            }
        }
        reader.finish();
    } catch (const FormatException& fex) {
        if (fex.diagnostic().code == ErrorCode::IoError) throw;
        raw_meta.index_complete = false;
        raw_meta.salvaged = true;
        raw_meta.integrity = (fex.diagnostic().code == ErrorCode::MissingTrailer)
                                 ? GrdIntegrityStatus::MissingIndexOnly
                                 : GrdIntegrityStatus::TruncatedChunkPayload;
        raw_meta.salvage_reason = fex.what();
        raw_meta.truncation_warning_offset = fex.diagnostic().byte_offset;
    }
    return raw_meta;
}

GR_DETAIL_DEF GrdMetadata verify_grd_file(const std::filesystem::path& path) {
    return detail::storage::scan_or_stream_grd_single_pass(path, 2048, {}, nullptr, true, false);
}

GR_DETAIL_DEF GrdMetadata inspect_grd_file(const std::filesystem::path& grd_path,
                                           bool allow_truncated_recovery) {
    std::ifstream in(grd_path, std::ios::binary | std::ios::ate);
    detail::storage::check_io(bool(in), "cannot open .grd file: " + grd_path.string());
    const auto file_size = static_cast<std::uint64_t>(in.tellg());
    detail::storage::check_io(file_size >= detail::storage::kGrdHeaderSize,
                              "file too small for GRD1 header: " + grd_path.string());

    in.seekg(0);
    std::array<std::uint8_t, detail::storage::kGrdHeaderSize> hdr_buf{};
    in.read(reinterpret_cast<char*>(hdr_buf.data()), static_cast<std::streamsize>(hdr_buf.size()));
    if (in.bad()) throw std::runtime_error("I/O error reading GRD1 header: " + grd_path.string());
    detail::storage::check_io(bool(in), "short GRD1 header: " + grd_path.string());

    GrdMetadata meta = detail::storage::parse_grd_file_header(hdr_buf);
    meta.file_bytes = file_size;

    std::uint64_t idx_off = 0;
    std::string footer_err;
    if (detail::storage::try_parse_grd_footer(in, file_size, meta, idx_off, footer_err)) {
        meta.index_complete = true;
        meta.integrity = GrdIntegrityStatus::Intact;
        meta.verified_chunks = 0;
        return meta;
    }

    if (!allow_truncated_recovery) {
        throw std::runtime_error("incomplete or corrupted GRD1 index trailer (" + footer_err +
                                 ") in " + grd_path.string());
    }
    in.close();
    return detail::storage::scan_or_stream_grd_single_pass(grd_path, 2048, {}, nullptr, true, false);
}

GR_DETAIL_DEF GrdMetadata write_grd_from_nestdaq(const std::filesystem::path& input_dat_or_grraw,
                                                 const std::filesystem::path& output_grd_path,
                                                 EventBuilderOptions builder_opts,
                                                 GrdWriteOptions write_opts) {
    detail::storage::check_io(std::filesystem::exists(input_dat_or_grraw),
                              "input file does not exist: " + input_dat_or_grraw.string());
    if (write_opts.events_per_chunk == 0) write_opts.events_per_chunk = 2048;

    AtomicOutputFile staging(output_grd_path, write_opts.allow_overwrite, input_dat_or_grraw);
    std::vector<char> out_io_buf;
    std::ofstream out;
    staging.open_ofstream(out, out_io_buf);

    GrdMetadata meta{};
    meta.format_version = 3;
    meta.compression_level = 3;
    detail::storage::write_grd_file_header(out, meta);

    detail::storage::AmaneqWriter writer(out, meta, write_opts.events_per_chunk);
    EventBuilder eb(builder_opts);
    EventBatch filtered;
    auto& raw_batch = write_opts.filter_hbf_id ? filtered : writer.buffer();
    auto drain_raw_batch = [&]() {
        if (!write_opts.filter_hbf_id) {
            writer.accept();
            return;
        }
        for (std::size_t i = 0; i < filtered.num_events(); ++i) {
            if (filtered.has_heartbeat[i] && filtered.hbf_id[i] == *write_opts.filter_hbf_id) {
                writer.append(filtered, i);
            }
        }
        filtered.clear_keep_capacity();
    };
    const ContainerMetadata cmeta = stream_records_auto(
        input_dat_or_grraw,
        [&](const RecordView& rec) {
            eb.accept_record(rec, raw_batch);
            if (raw_batch.num_events()) drain_raw_batch();
        },
        builder_opts.reader,
        false);

    eb.finish(raw_batch);
    drain_raw_batch();
    writer.flush();

    if (write_opts.filter_hbf_id && meta.total_events == 0) {
        throw std::runtime_error("HBF " + std::to_string(*write_opts.filter_hbf_id) +
                                 " not found in " + input_dat_or_grraw.string());
    }

    const auto& sum = eb.summary();
    meta.run = (eb.current_run() != 0) ? eb.current_run() : cmeta.run;
    meta.start_unixtime = (eb.current_start_unixtime() != 0) ? eb.current_start_unixtime() : cmeta.start_unixtime;
    meta.run_comment = !eb.current_run_comment().empty() ? eb.current_run_comment() : cmeta.run_comment;
    if (sum.full_timeframes > 0) meta.flags |= grd_flag::kFullTimeFrameSliced;
    meta.acquisition = describe_acquisition(builder_opts);
    meta.acquisition.tap = cmeta.is_raw_tap;
    meta.acquisition.sampled = cmeta.is_sampled_tap;
    meta.acquisition.sequenced = cmeta.acquisition.sequenced;
    meta.acquisition.gaps = cmeta.tap_sequence_gaps;
    meta.acquisition.selected_hbf = write_opts.filter_hbf_id;
    if (cmeta.is_sampled_tap) meta.flags |= grd_flag::kSampledOnlineTap;

    meta.total_meta_frames = sum.meta_frames;
    meta.dropped_empty_meta_frames = sum.empty_meta_records;
    meta.slice_frames = sum.slice_frames;
    meta.full_timeframes = sum.full_timeframes;
    meta.total_hbf_frames = sum.total_hbf_frames;
    meta.total_throttling_words = sum.raw_throttling_words;
    meta.raw_leading_words = sum.raw_leading_words;
    meta.raw_trailing_words = sum.raw_trailing_words;
    meta.trigger_summary = sum;

    detail::storage::finalize_grd_file(out, meta);
    staging.commit_ofstream(out);
    meta.file_bytes = std::filesystem::file_size(output_grd_path);
    return meta;
}

GR_DETAIL_DEF GrdMetadata extract_grd_by_hbf(const std::filesystem::path& input_grd_path,
                                             const std::filesystem::path& output_grd_path,
                                             std::uint32_t target_hbf_id,
                                             bool allow_overwrite) {
    verify_output_path_safety(output_grd_path, input_grd_path, allow_overwrite);
    const GrdMetadata src_meta = inspect_grd_file(input_grd_path, false);

    AtomicOutputFile staging(output_grd_path, allow_overwrite, input_grd_path);

    std::vector<char> in_io_buf(256 * 1024);
    std::ifstream in;
    in.rdbuf()->pubsetbuf(in_io_buf.data(), static_cast<std::streamsize>(in_io_buf.size()));
    in.open(input_grd_path, std::ios::binary);
    detail::storage::check_io(bool(in), "cannot open .grd input: " + input_grd_path.string());

    std::vector<char> out_io_buf;
    std::ofstream out;
    staging.open_ofstream(out, out_io_buf);

    GrdMetadata dst_meta{};
    dst_meta.format_version = 3;
    dst_meta.flags = src_meta.flags;
    dst_meta.acquisition = src_meta.acquisition;
    dst_meta.acquisition.selected_hbf = target_hbf_id;
    dst_meta.compression_level = 3;
    dst_meta.run = src_meta.run;
    dst_meta.start_unixtime = src_meta.start_unixtime;
    dst_meta.run_comment = src_meta.run_comment;
    detail::storage::write_grd_file_header(out, dst_meta);

    detail::storage::ChunkDecoder inflater;
    EventBatch chunk_batch;
    detail::storage::AmaneqWriter writer(out, dst_meta, 2048);
    for (const auto& c : src_meta.chunks) {
        if (c.event_count == 0) continue;
        if (c.last_hbf_id != 0 && (target_hbf_id < c.first_hbf_id || target_hbf_id > c.last_hbf_id)) {
            continue;
        }
        const ByteSpan raw = detail::storage::decode_one_grd_chunk(in, c, inflater);
        chunk_batch.clear_keep_capacity();
        detail::storage::decode_amaneq_batch_chunk(raw, chunk_batch, nullptr);
        detail::storage::check_grd_format(chunk_batch.num_events() == c.event_count,
                                          "GRD1 chunk decoded event count differs from chunk header");
        for (std::size_t ev = 0; ev < chunk_batch.num_events(); ++ev) {
            if (chunk_batch.has_heartbeat[ev] && chunk_batch.hbf_id[ev] == target_hbf_id) {
                writer.append(chunk_batch, ev);
            }
        }
    }
    writer.flush();
    if (dst_meta.total_events == 0) {
        throw std::runtime_error("HBF " + std::to_string(target_hbf_id) +
                                 " not found in " + input_grd_path.string());
    }
    dst_meta.slice_frames = dst_meta.total_events;
    dst_meta.raw_leading_words = dst_meta.total_items;
    detail::storage::finalize_grd_file(out, dst_meta);
    staging.commit_ofstream(out);
    dst_meta.file_bytes = std::filesystem::file_size(output_grd_path);
    return dst_meta;
}

GR_DETAIL_DEF GrdMetadata stream_grd_events(const std::filesystem::path& grd_path,
                                            std::size_t micro_batch_events,
                                            const std::function<void(EventBatch&)>& on_batch,
                                            const DetectorCalib* calib,
                                            bool allow_truncated_recovery) {
    return detail::storage::scan_or_stream_grd_single_pass(
        grd_path, micro_batch_events, on_batch, calib, allow_truncated_recovery, true);
}

GR_DETAIL_DEF DecodedRun stream_event_batches(const std::filesystem::path& input_path,
                                              const std::function<void(EventBatch&)>& on_batch,
                                              EventBuilderOptions builder_opts,
                                              std::size_t micro_batch_events,
                                              bool allow_truncated_recovery) {
    if (micro_batch_events == 0) micro_batch_events = 2048;
    DecodedRun result{};

    if (is_grd_file(input_path)) {
        const GrdMetadata gm = stream_grd_events(
            input_path, micro_batch_events, on_batch, builder_opts.calib, allow_truncated_recovery);
        result.container.acquisition = gm.acquisition;
        result.container.run = gm.run;
        result.container.start_unixtime = gm.start_unixtime;
        result.container.run_comment = gm.run_comment;
        result.container.original_bytes = gm.file_bytes;
        result.container.index_complete = gm.index_complete;
        result.container.salvaged = !gm.index_complete;
        result.container.integrity = gm.integrity;
        result.container.salvage_reason = gm.salvage_reason;
        result.container.declared_events_known = gm.declared_counts_known;
        result.container.declared_events = gm.declared_events;
        result.container.recovered_events = gm.recovered_events;
        result.container.verified_chunks = gm.verified_chunks;
        result.container.is_raw_tap = gm.acquisition.tap;
        result.container.is_sampled_tap = gm.acquisition.sampled;
        result.container.tap_sequence_gaps = gm.acquisition.gaps;
        result.container.truncation_warning_offset = gm.first_unreadable_offset;
        result.trigger_summary = gm.trigger_summary;
        return result;
    }

    EventBuilder eb(builder_opts);
    EventBatch batch;
    auto flush_batch = [&]() {
        if (!batch.num_events()) return;
        batch.provenance.run = eb.current_run();
        batch.provenance.start_unixtime = eb.current_start_unixtime();
        batch.provenance.run_comment = eb.current_run_comment();
        batch.provenance.source_identifier = input_path.filename().string();
        if (builder_opts.calib) batch.provenance.calib_id = builder_opts.calib->calib_id;
        batch.provenance.stats.input_events = batch.num_events();
        batch.provenance.stats.total_raw_hits = batch.raw_hits.size();
        if (on_batch) on_batch(batch);
        batch.clear_keep_capacity();
    };

    ContainerMetadata cmeta = stream_records_auto(
        input_path,
        [&](const RecordView& rec) {
            eb.accept_record(rec, batch);
            if (batch.num_events() >= micro_batch_events) flush_batch();
        },
        builder_opts.reader,
        allow_truncated_recovery);

    if (cmeta.salvaged) {
        // Best-effort flush of any already-completed events in builder without throwing on missing trailer
        try {
            eb.finish(batch);
        } catch (const FormatException&) {
        }
    } else {
        eb.finish(batch);
    }
    flush_batch();

    cmeta.acquisition = describe_acquisition(builder_opts);
    cmeta.acquisition.tap = cmeta.is_raw_tap;
    cmeta.acquisition.sampled = cmeta.is_sampled_tap;
    cmeta.acquisition.gaps = cmeta.tap_sequence_gaps;
    if (eb.current_run() != 0) cmeta.run = eb.current_run();
    if (eb.current_start_unixtime() != 0) cmeta.start_unixtime = eb.current_start_unixtime();
    if (!eb.current_run_comment().empty()) cmeta.run_comment = eb.current_run_comment();
    cmeta.recovered_events = eb.total_emitted_events();

    result.container = std::move(cmeta);
    result.trigger_summary = eb.summary();
    return result;
}

#endif // GR_STORAGE_DETAIL_ONLY

} // namespace gr
