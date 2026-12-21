#pragma once

#ifndef GR_DETAIL_DEF
#define GR_DETAIL_DEF
#endif

#include "../endian.hpp"
#include "../event_builder.hpp"
#include "../quality.hpp"
#include "../storage.hpp"
#include "event_copy.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <type_traits>

namespace gr {
namespace detail::event_builder {

inline constexpr std::int64_t kHbfTicks4ns = 1ll << 17; // 131072 ticks * 4 ns = 524.288 us

inline constexpr std::uint8_t expected_second_delim_tag(std::uint16_t fem_type) noexcept {
    return (fem_type >= 5) ? 0x1eu : 0x1cu;
}

} // namespace detail::event_builder

GR_DETAIL_DEF std::optional<std::uint32_t> EventBuilder::ParsedSliceOrMeta::consensus_heartbeat() const {
    if (hb_issue || boards.empty()) return std::nullopt;
    std::optional<std::uint32_t> hb;
    for (const auto& b : boards) {
        if (!hb) hb = b.hb_id;
        else if (*hb != b.hb_id) return std::nullopt;
    }
    return hb;
}

GR_DETAIL_DEF bool EventBuilder::ParsedSliceOrMeta::within_window(std::int64_t trg_4ns, int before, int after) const noexcept {
    if (word_count == 0) return true;
    return *earliest_4ns >= (trg_4ns - before) && *latest_4ns <= (trg_4ns + after);
}

GR_DETAIL_DEF EventBuilder::EventBuilder(EventBuilderOptions opts)
    : opts_(opts), stream_reader_(opts.reader) {
    if (opts_.before_ticks_4ns < 0 || opts_.after_ticks_4ns < 0) {
        throw std::invalid_argument("EventBuilder window ticks must be non-negative");
    }
    if (!opts_.full_hw_trigger && opts_.calib && opts_.calib->full_hw_trigger) {
        opts_.full_hw_trigger = opts_.calib->full_hw_trigger;
    }
    if (opts_.calib) {
        opts_.hbf_order |= opts_.calib->hbf_order;
        opts_.full_hbf |= opts_.calib->full_hbf;
    }
    if (opts_.full_hbf && opts_.full_hw_trigger) {
        throw std::invalid_argument("choose FULL heartbeat or hardware trigger mode");
    }
    fem_stats_cache_.reserve(16);
}

GR_DETAIL_DEF EventBuilder::ParsedBoard EventBuilder::acquire_board() {
    if (!board_pool_.empty()) {
        ParsedBoard b = std::move(board_pool_.back());
        board_pool_.pop_back();
        b.fem_id = 0;
        b.fem_type = 0;
        b.delim1 = 0;
        b.delim2 = 0;
        b.hb_id = 0;
        b.hb_flags = 0;
        b.hits.clear();
        return b;
    }
    return ParsedBoard{};
}

GR_DETAIL_DEF EventBuilder::ParsedSliceOrMeta EventBuilder::acquire_frame() {
    if (!frame_pool_.empty()) {
        ParsedSliceOrMeta f = std::move(frame_pool_.back());
        frame_pool_.pop_back();
        f.seq = 0;
        f.file_offset = 0;
        f.tf_id = 0;
        f.tf_type = 0;
        f.is_meta = false;
        f.flagged = false;
        f.hb_issue = false;
        f.filter_blocks = 0;
        f.trigger_lists = 0;
        f.triggers.clear();
        f.boards.clear();
        f.word_count = 0;
        f.earliest_4ns.reset();
        f.latest_4ns.reset();
        return f;
    }
    return ParsedSliceOrMeta{};
}

GR_DETAIL_DEF void EventBuilder::recycle_frame(ParsedSliceOrMeta&& f) {
    for (auto& b : f.boards) {
        b.hits.clear();
        if (board_pool_.size() < 256) {
            board_pool_.push_back(std::move(b));
        }
    }
    f.boards.clear();
    f.triggers.clear();
    if (frame_pool_.size() < 64) {
        frame_pool_.push_back(std::move(f));
    }
}

GR_DETAIL_DEF void EventBuilder::recycle_full_bucket(FullHbfBucket&& bucket) {
    for (auto& b : bucket.boards) {
        b.hits.clear();
        if (board_pool_.size() < 256) {
            board_pool_.push_back(std::move(b));
        }
    }
    bucket.boards.clear();
    bucket.filter_triggers.clear();
}

GR_DETAIL_DEF void EventBuilder::add_raw_trigger_type(std::uint32_t typ) noexcept {
    for (auto& e : raw_type_cache_) {
        if (e.used) {
            if (e.type == typ) {
                ++e.count;
                return;
            }
        } else {
            e.used = true;
            e.type = typ;
            e.count = 1;
            return;
        }
    }
    summary_.trigger_words_by_raw_type[typ] += 1;
}

GR_DETAIL_DEF ObservedFemInfo& EventBuilder::get_fem_stat(std::uint32_t fem_id) {
    for (const auto& kv : fem_stats_cache_) {
        if (kv.first == fem_id) return *kv.second;
    }
    ObservedFemInfo& info = summary_.observed_fems[fem_id];
    fem_stats_cache_.emplace_back(fem_id, &info);
    return info;
}

GR_DETAIL_DEF void EventBuilder::reset() {
    stream_reader_.reset();
    current_run_ = 0;
    current_start_unixtime_ = 0;
    current_run_comment_.clear();
    tf_seq_ = 0;
    emitted_events_ = 0;
    if (pending_meta_) {
        recycle_frame(std::move(*pending_meta_));
        pending_meta_.reset();
    }
    for (auto& s : pending_slices_) {
        recycle_frame(std::move(s));
    }
    pending_slices_.clear();
    queue_.clear();
    queued_ = 0;
    raw_type_cache_.fill({});
    window_counts_.fill(0);
    trigger_counts_.fill(0);
    queued_bytes_ = 0;
    next_.reset();
    seen_.reset();
    started_ = locked_ = warned_missing_ = warned_duplicate_ = warned_reverse_ = false;
    if (full_prev_) {
        recycle_full_bucket(std::move(*full_prev_));
        full_prev_.reset();
    }
    if (full_curr_) {
        recycle_full_bucket(std::move(*full_curr_));
        full_curr_.reset();
    }
    seen_fems_.clear();
    tf_triggers_.clear();
    emit_triggers_.clear();
    fem_stats_cache_.clear();
    summary_ = TriggerAssociationSummary{};
}

GR_DETAIL_DEF void EventBuilder::account_raw_word_tag(ObservedFemInfo& fstat,
                                                      std::uint8_t tag,
                                                      std::uint16_t fem_type,
                                                      std::uint16_t channel) noexcept {
    switch (classify_amaneq_tag(tag, fem_type)) {
    case AmaneqWordClass::TdcLeading:
        summary_.raw_leading_words += 1;
        fstat.leading_hits += 1;
        if (!fstat.first_leading_channel) fstat.first_leading_channel = channel;
        break;
    case AmaneqWordClass::TdcTrailing:
        summary_.raw_trailing_words += 1;
        fstat.trailing_hits += 1;
        break;
    case AmaneqWordClass::Throttling:
        summary_.raw_throttling_words += 1;
        break;
    default: break;
    }
}

GR_DETAIL_DEF void EventBuilder::feed_bytes(ByteSpan chunk, EventBatch& out) {
    stream_reader_.feed(chunk, [&](const RecordView& rec) { accept_record(rec, out); });
}

GR_DETAIL_DEF void EventBuilder::accept_record(const RecordView& rec, EventBatch& out) {
    const auto k = rec.header.kind;
    if (k == RecordKind::FileSinkHeaderV0 || k == RecordKind::FileSinkHeaderV1) {
        finish_segment(out);
        const auto run = read_le<std::uint64_t>(rec.raw_bytes, 24);
        if (run != current_run_) warned_missing_ = warned_duplicate_ = warned_reverse_ = false;
        current_run_ = run;
        out.provenance.run = current_run_;
        if (rec.raw_bytes.size() >= 40) {
            const std::uint64_t ts = read_le<std::uint64_t>(rec.raw_bytes, 32);
            if (ts != 0) {
                current_start_unixtime_ = ts;
                out.provenance.start_unixtime = ts;
            }
        }
        if (rec.raw_bytes.size() > 48) {
            const std::size_t max_end = std::min<std::size_t>(rec.raw_bytes.size(), 304);
            std::string com;
            for (std::size_t i = 48; i < max_end; ++i) {
                const char c = static_cast<char>(rec.raw_bytes[i]);
                if (c == '\0') break;
                com.push_back(c);
            }
            if (!com.empty()) {
                current_run_comment_ = com;
                out.provenance.run_comment = std::move(com);
            }
        }
        return;
    }
    if (k == RecordKind::FileSinkTrailerV0 || k == RecordKind::FileSinkTrailerV1) {
        finish_segment(out);
        return;
    }
    if (k == RecordKind::UnknownSized) {
        return;
    }
    if (k == RecordKind::TimeFrameV0 || k == RecordKind::SubTimeFrameV0 ||
        k == RecordKind::SubTimeFrameV1) {
        ++tf_seq_;
        process_legacy_or_standalone(rec);
        return;
    }
    if (k != RecordKind::TimeFrameV1) {
        throw FormatException(ErrorCode::UnknownMagic, rec.file_offset,
                              "unexpected NestDAQ top-level record");
    }

    ++tf_seq_;
    const unsigned role = tf_role(rec.header.type_flags);
    if (role == 1 || role == 2) {
        ParsedSliceOrMeta frame = parse_meta_or_slice(rec);
        if (frame.is_meta) {
            if (pending_meta_ || !pending_slices_.empty()) {
                commit_meta_group(out);
            }
            pending_meta_ = std::move(frame);
        } else {
            pending_slices_.push_back(std::move(frame));
        }
    } else if (role == 0) {
        commit_meta_group(out);
        process_full_tf(rec, out);
    } else {
        throw FormatException(ErrorCode::UnknownMagic, rec.file_offset,
                              "unknown TIMEFRM role " + std::to_string(role));
    }
}

GR_DETAIL_DEF void EventBuilder::finish(EventBatch& out) {
    if (stream_reader_.bytes_consumed() > 0 || (tf_seq_ == 0 && current_run_ == 0)) {
        stream_reader_.finish();
    }
    finish_segment(out);
    if (current_run_ != 0 && out.provenance.run == 0) out.provenance.run = current_run_;
    if (current_start_unixtime_ != 0 && out.provenance.start_unixtime == 0) {
        out.provenance.start_unixtime = current_start_unixtime_;
    }
    if (!current_run_comment_.empty() && out.provenance.run_comment.empty()) {
        out.provenance.run_comment = current_run_comment_;
    }
    out.provenance.stats.input_events = out.num_events();
    if (opts_.calib) {
        out.provenance.calib_id = opts_.calib->calib_id;
    }
}

GR_DETAIL_DEF EventBuilder::ParsedSliceOrMeta EventBuilder::parse_meta_or_slice(const RecordView& rec) {
    ParsedSliceOrMeta f = acquire_frame();
    f.seq = tf_seq_;
    f.file_offset = rec.file_offset;
    f.tf_id = read_le<std::uint32_t>(rec.raw_bytes, 16);
    const std::uint32_t expected_sources = read_le<std::uint32_t>(rec.raw_bytes, 20);
    f.tf_type = rec.header.type_flags;
    f.is_meta = (tf_role(rec.header.type_flags) == 1);
    f.flagged = ((rec.header.type_flags & 0xff00u) != 0);
    if (f.boards.capacity() < expected_sources && expected_sources <= 64) {
        f.boards.reserve(expected_sources);
    }

    bool unknown_child = false;
    std::uint32_t declared_triggers = 0;
    for_each_child_record(rec.payload_bytes, rec.file_offset + rec.header.header_length,
                          opts_.reader.allow_unknown_sized_records,
                          [&](const RecordView& child) {
        if (child.header.kind == RecordKind::UnknownSized) { unknown_child = true; return; }
        if (child.header.kind == RecordKind::FilterLogicV1) {
            ++f.filter_blocks;
            const std::uint32_t flt_id = read_le<std::uint32_t>(child.raw_bytes, 16);
            const std::uint32_t declared = read_le<std::uint32_t>(child.raw_bytes, 20);
            declared_triggers += declared;
            if (flt_id != f.tf_id) {
                throw FormatException(ErrorCode::ParentIdMismatch, child.file_offset,
                                      "FLTLOGI id differs from TF id");
            }
            const std::size_t before_count = f.triggers.size();
            for_each_child_record(child.payload_bytes, child.file_offset + child.header.header_length,
                                  opts_.reader.allow_unknown_sized_records,
                                  [&](const RecordView& trg) {
                if (trg.header.kind != RecordKind::TriggerTimeV1) {
                    throw FormatException(ErrorCode::UnknownMagic, trg.file_offset,
                                          "expected TRGTIME in FLTLOGI");
                }
                ++f.trigger_lists;
                if (trg.payload_bytes.size() % 8 != 0) {
                    throw FormatException(ErrorCode::PartialWord, trg.file_offset + trg.header.header_length,
                                          "partial TRGTIME entry");
                }
                for (std::size_t pos = 0; pos < trg.payload_bytes.size(); pos += 8) {
                    f.triggers.emplace_back(read_le<std::uint32_t>(trg.payload_bytes, pos),
                                            read_le<std::uint32_t>(trg.payload_bytes, pos + 4));
                }
            });
            if (f.triggers.size() - before_count != declared) {
                throw FormatException(ErrorCode::FilterCountMismatch, child.file_offset,
                                      "FLTLOGI trigger count differs from TRGTIME words");
            }
            return;
        }
        if (child.header.kind != RecordKind::SubTimeFrameV1) {
            throw FormatException(ErrorCode::UnknownMagic, child.file_offset,
                                  "expected SUBTIME or FLTLOGI inside TIMEFRM");
        }

        const std::uint32_t stf_id = read_le<std::uint32_t>(child.raw_bytes, 16);
        const std::uint32_t fem_type_u32 = read_le<std::uint32_t>(child.raw_bytes, 20);
        const std::uint32_t fem_id = read_le<std::uint32_t>(child.raw_bytes, 24);
        if (stf_id != f.tf_id) {
            throw FormatException(ErrorCode::ParentIdMismatch, child.file_offset,
                                  "SUBTIME parent id mismatch");
        }
        if (fem_type_u32 != 5 && fem_type_u32 != 6 && fem_type_u32 != 7) {
            throw FormatException(ErrorCode::UnsupportedFemType, child.file_offset,
                                  "unsupported sliced AMANEQ FEM type " + std::to_string(fem_type_u32));
        }
        if (f.find_board(fem_id) != nullptr) {
            throw FormatException(ErrorCode::DuplicateFem, child.file_offset,
                                  "duplicate FEM id in TIMEFRM");
        }
        ObservedFemInfo& fstat = get_fem_stat(fem_id);
        f.boards.push_back(acquire_board());
        ParsedBoard& board = f.boards.back();
        board.fem_id = fem_id;
        board.fem_type = static_cast<std::uint16_t>(fem_type_u32);

        std::uint32_t fragments = 0;
        for_each_child_record(child.payload_bytes, child.file_offset + child.header.header_length,
                              opts_.reader.allow_unknown_sized_records,
                              [&](const RecordView& hb) {
            if (hb.header.kind != RecordKind::HeartbeatFrameV1) {
                throw FormatException(ErrorCode::UnknownMagic, hb.file_offset,
                                      "expected HRTBEAT inside SUBTIME");
            }
            ++fragments;
            summary_.total_hbf_frames += 1;
            const ByteSpan payload = hb.payload_bytes;
            if (payload.size() % 8 != 0) {
                throw FormatException(ErrorCode::PartialWord, hb.file_offset,
                                      "partial 64-bit detector word");
            }
            if (payload.size() < 16 ||
                (payload[payload.size() - 9] >> 2) != 0x1c ||
                (payload[payload.size() - 1] >> 2) !=
                    detail::event_builder::expected_second_delim_tag(board.fem_type)) {
                f.hb_issue = true;
                return;
            }
            board.delim1 = read_le<std::uint64_t>(payload, payload.size() - 16);
            board.delim2 = read_le<std::uint64_t>(payload, payload.size() - 8);
            const auto d1 = unpack_amaneq_word(board.delim1, board.fem_type);
            board.hb_id = d1.heartbeat;
            board.hb_flags = d1.hb_flags;

            if (f.is_meta) return;

            const std::size_t nwords = (payload.size() - 16) / 8;
            if (board.hits.capacity() < board.hits.size() + nwords) {
                board.hits.reserve(board.hits.size() + nwords);
            }
            const std::size_t data_end = payload.size() - 16;
            const std::uint64_t hb_data_off = hb.file_offset + hb.header.header_length;
            auto parse_words = [&](auto type_tag) {
                constexpr std::uint16_t kType = decltype(type_tag)::value;
                std::int64_t lo = 0;
                std::int64_t hi = 0;
                bool has_range = f.earliest_4ns.has_value();
                if (has_range) {
                    lo = *f.earliest_4ns;
                    hi = *f.latest_4ns;
                }
                for (std::size_t pos = 0; pos < data_end; pos += 8) {
                    const std::uint64_t w = read_le<std::uint64_t>(payload, pos);
                    const auto tag = static_cast<std::uint8_t>((w >> 58) & 0x3fu);
                    std::uint16_t ch = 0;
                    std::uint32_t raw_tdc = 0;
                    std::uint32_t raw_tot = 0;
                    bool has_tot = false;
                    std::int64_t t4 = 0;
                    if (tag == 0x0b) {
                        if constexpr (kType == 6) {
                            ch = static_cast<std::uint16_t>((w >> 50) & 0xffull);
                            raw_tdc = static_cast<std::uint32_t>((w >> 15) & 0x7ffffull);
                            t4 = static_cast<std::int64_t>(raw_tdc >> 2);
                            has_tot = true;
                            raw_tot = static_cast<std::uint32_t>((w >> 34) & 0xffffull);
                        } else {
                            ch = static_cast<std::uint16_t>((w >> 51) & 0x7full);
                            raw_tdc = static_cast<std::uint32_t>(w & 0x1fffffffull);
                            t4 = static_cast<std::int64_t>(raw_tdc >> 12);
                            if constexpr (kType != 7) {
                                has_tot = true;
                                raw_tot = static_cast<std::uint32_t>((w >> 29) & 0x3fffffull);
                            }
                        }
                        summary_.raw_leading_words += 1;
                        fstat.leading_hits += 1;
                        if (!fstat.first_leading_channel) fstat.first_leading_channel = ch;
                    } else {
                        const auto dw = unpack_amaneq_word(w, kType);
                        if (!is_measurement_or_throttle(dw.tag, kType)) {
                            throw FormatException(ErrorCode::InvalidWordTag,
                                                  hb_data_off + pos,
                                                  "unsupported sliced AMANEQ data word");
                        }
                        account_raw_word_tag(fstat, dw.tag, kType, dw.channel);
                        ch = dw.channel;
                        raw_tdc = dw.raw_tdc;
                        raw_tot = dw.raw_tot;
                        has_tot = dw.has_tot;
                        t4 = static_cast<std::int64_t>(dw.tdc_4ns);
                    }
                    ++f.word_count;
                    if (!has_range) {
                        lo = hi = t4;
                        has_range = true;
                    } else {
                        if (t4 < lo) lo = t4;
                        if (t4 > hi) hi = t4;
                    }
                    board.hits.push_back(RawHit{
                        fem_id,
                        kType,
                        ch,
                        tag,
                        has_tot,
                        0,
                        raw_tdc,
                        raw_tot,
                        0});
                }
                if (has_range) {
                    f.earliest_4ns = lo;
                    f.latest_4ns = hi;
                }
            };
            switch (board.fem_type) {
            case 6: parse_words(std::integral_constant<std::uint16_t, 6>{}); break;
            case 5: parse_words(std::integral_constant<std::uint16_t, 5>{}); break;
            case 7: parse_words(std::integral_constant<std::uint16_t, 7>{}); break;
            default: break;
            }
        });
        if (fragments != 1) f.hb_issue = true;
    });

    if (f.boards.size() != expected_sources) {
        throw FormatException(ErrorCode::SourceCountMismatch, rec.file_offset,
                              "TF source count differs from SUBTIME records");
    }
    if (f.is_meta && !f.flagged && !unknown_child && f.filter_blocks == 1 && !declared_triggers) {
        ++summary_.empty_meta_records;
    }
    return f;
}

GR_DETAIL_DEF void EventBuilder::commit_meta_group(EventBatch& out) {
    if (!pending_meta_ && pending_slices_.empty()) return;
    HbfGroup group;
    group.meta.swap(pending_meta_);
    group.slices.swap(pending_slices_);
    auto id = group.meta ? group.meta->consensus_heartbeat() : std::nullopt;
    if (!id) {
        if (opts_.hbf_order) throw std::runtime_error("cannot order a META group without a unique heartbeat");
        emit_meta_group(group, out);
        return;
    }
    accept_group(*id, std::move(group), out);
}

GR_DETAIL_DEF void EventBuilder::note_missing(std::uint64_t n) {
    if (!n) return;
    summary_.missing_hbf += n;
    if (opts_.warn_hbf && !warned_missing_) {
        std::fprintf(stderr, "[WARN] run %llu: missing HBF detected\n",
                     static_cast<unsigned long long>(current_run_));
        warned_missing_ = true;
    }
}

GR_DETAIL_DEF void EventBuilder::expire_before(std::int64_t bound) {
    const auto end = std::min(bound, high_ + 1);
    std::uint64_t missing = 0;
    while (low_ < end) {
        const auto slot = static_cast<std::size_t>(low_++) % kHistory;
        missing += !seen_[slot];
        seen_.reset(slot);
    }
    if (low_ < bound) {
        missing += static_cast<std::uint64_t>(bound - low_);
        low_ = bound;
    }
    note_missing(missing);
}

GR_DETAIL_DEF void EventBuilder::accept_group(std::uint32_t hb, HbfGroup&& group, EventBatch& out) {
    if (!started_) {
        low_ = high_ = last_ = hb;
        started_ = true;
    }
    const auto delta = hb_delta_24(hb, static_cast<std::uint32_t>(high_));
    const auto id = high_ + delta;
    if (id < last_) {
        ++summary_.reversed_hbf;
        if (opts_.warn_hbf && !opts_.hbf_order && !warned_reverse_) {
            std::fprintf(stderr, "[WARN] run %llu: HBF out of order (%u -> %u)\n",
                         static_cast<unsigned long long>(current_run_),
                         static_cast<unsigned>(last_ & 0xffffff), hb);
            warned_reverse_ = true;
        }
    }
    last_ = id;
    if (id <= high_ - kHistory || delta == -(1 << 23)) {
        ++summary_.late_hbf;
        if (opts_.hbf_order) throw std::runtime_error("HBF beyond the 4096-frame ordering window");
        emit_group(group, out);
        return;
    }
    if (id > high_) {
        expire_before(id - kHistory + 1);
        high_ = id;
    }
    low_ = std::min(low_, id);
    const auto slot = static_cast<std::size_t>(id) % kHistory;
    if (seen_[slot]) {
        ++summary_.duplicate_hbf;
        if (opts_.warn_hbf && !warned_duplicate_) {
            std::fprintf(stderr, "[WARN] run %llu: duplicate HBF %u skipped\n",
                         static_cast<unsigned long long>(current_run_), hb);
            warned_duplicate_ = true;
        }
        if (group.full) recycle_full_bucket(std::move(*group.full));
        return;
    }
    seen_.set(slot);
    if (!opts_.hbf_order) {
        emit_group(group, out);
        return;
    }
    if (!next_ || (!locked_ && id < *next_)) next_ = id;
    if (id < *next_) throw std::runtime_error("HBF arrived after its output was finalized");
    if (queue_.empty()) queue_.resize(kHistory);
    if (high_ - *next_ >= kHistory) {
        locked_ = true;
        drain_groups(out, false);
        *next_ = std::max(*next_, high_ - kHistory + 1);
    }
    if (queue_[slot]) throw std::logic_error("occupied HBF ordering slot");
    auto cost = [](const auto& boards) {
        std::size_t n = boards.capacity() * sizeof(ParsedBoard);
        for (const auto& b : boards) n += b.hits.capacity() * sizeof(RawHit);
        return n;
    };
    group.bytes = sizeof(HbfGroup) + group.slices.capacity() * sizeof(ParsedSliceOrMeta);
    if (group.full) group.bytes += cost(group.full->boards) + group.full->filter_triggers.capacity() * 8;
    if (group.meta) group.bytes += cost(group.meta->boards) + group.meta->triggers.capacity() * 8;
    for (const auto& s : group.slices) group.bytes += cost(s.boards) + s.triggers.capacity() * 8;
    queued_bytes_ += group.bytes;
    if (queued_bytes_ > (256u << 20)) throw std::runtime_error("HBF ordering buffer exceeds 256 MiB");
    queue_[slot].emplace(std::move(group));
    ++queued_;
    if (high_ - *next_ >= kHistory - 1) locked_ = true;
    if (locked_) drain_groups(out, false);
}

GR_DETAIL_DEF void EventBuilder::drain_groups(EventBatch& out, bool finish) {
    while (queued_) {
        auto& entry = queue_[static_cast<std::size_t>(*next_) % kHistory];
        if (!entry) {
            if (!finish && high_ - *next_ < kHistory) break;
        } else {
            queued_bytes_ -= entry->bytes;
            emit_group(*entry, out);
            entry.reset();
            --queued_;
        }
        ++*next_;
    }
}

GR_DETAIL_DEF void EventBuilder::flush_full(EventBatch& out) {
    if (full_curr_) emit_full_hbf(full_prev_ ? &*full_prev_ : nullptr, *full_curr_, nullptr, out);
    if (full_prev_) {
        recycle_full_bucket(std::move(*full_prev_));
        full_prev_.reset();
    }
    if (full_curr_) {
        recycle_full_bucket(std::move(*full_curr_));
        full_curr_.reset();
    }
}

GR_DETAIL_DEF void EventBuilder::emit_group(HbfGroup& group, EventBatch& out) {
    if (!group.full) {
        if (full_curr_) flush_full(out);
        emit_meta_group(group, out);
        return;
    }
    if (full_curr_) emit_full_hbf(full_prev_ ? &*full_prev_ : nullptr, *full_curr_, &*group.full, out);
    if (full_prev_) recycle_full_bucket(std::move(*full_prev_));
    full_prev_ = std::move(full_curr_);
    full_curr_ = std::move(group.full);
}

GR_DETAIL_DEF void EventBuilder::finish_segment(EventBatch& out) {
    commit_meta_group(out);
    drain_groups(out, true);
    flush_full(out);
    if (started_) expire_before(high_ + 1);
    started_ = locked_ = false;
    seen_.reset();
    next_.reset();
}

GR_DETAIL_DEF void EventBuilder::emit_meta_group(HbfGroup& group, EventBatch& out) {
    auto& meta = group.meta;
    auto& slices = group.slices;
    const auto empty_trgs = std::vector<std::pair<std::uint32_t, std::uint32_t>>{};
    const auto& entries = meta ? meta->triggers : empty_trgs;

    if (meta) {
        if (entries.size() >= trigger_counts_.size()) {
            ++summary_.meta_by_trigger_count[entries.size()];
        } else if (++trigger_counts_[entries.size()] == 1) {
            summary_.meta_by_trigger_count.emplace(entries.size(), 1);
        }
        summary_.meta_frames += 1;
        summary_.trigger_words += entries.size();
        for (const auto& [tick, typ] : entries) {
            (void)tick;
            add_raw_trigger_type(typ);
        }
    }

    TriggerMatchStatus problem = TriggerMatchStatus::Matched;
    if (!meta) {
        problem = TriggerMatchStatus::MissingMeta;
    } else if (meta->filter_blocks != 1 || meta->trigger_lists != 1) {
        problem = TriggerMatchStatus::UnexpectedSlicerLayout;
    } else {
        for (const auto& s : slices) {
            if (s.filter_blocks != 0) {
                problem = TriggerMatchStatus::UnexpectedSlicerLayout;
                break;
            }
        }
    }

    if (problem == TriggerMatchStatus::Matched) {
        if (meta->flagged ||
            std::any_of(slices.begin(), slices.end(), [](const auto& s) { return s.flagged; })) {
            problem = TriggerMatchStatus::FlaggedTimeFrame;
        } else if (slices.size() != entries.size()) {
            problem = TriggerMatchStatus::GroupCountMismatch;
        } else {
            const auto meta_hb = meta->consensus_heartbeat();
            if (!meta_hb) {
                problem = TriggerMatchStatus::HeartbeatUnknown;
            } else {
                for (const auto& s : slices) {
                    const auto shb = s.consensus_heartbeat();
                    if (!shb) { problem = TriggerMatchStatus::HeartbeatUnknown; break; }
                    if (s.tf_id != meta->tf_id || *shb != *meta_hb) {
                        problem = TriggerMatchStatus::GroupIdMismatch;
                        break;
                    }
                    if (s.boards.size() != meta->boards.size()) {
                        problem = TriggerMatchStatus::FemSetMismatch;
                        break;
                    }
                    for (std::size_t k = 0; k < meta->boards.size(); ++k) {
                        const auto& mb = meta->boards[k];
                        const ParsedBoard* sb = s.find_board(mb.fem_id, k);
                        if (!sb || sb->fem_type != mb.fem_type) {
                            problem = TriggerMatchStatus::FemSetMismatch;
                            break;
                        }
                        if (sb->delim1 != mb.delim1 || sb->delim2 != mb.delim2) {
                            problem = TriggerMatchStatus::CopiedDelimiterMismatch;
                            break;
                        }
                    }
                    if (problem != TriggerMatchStatus::Matched) break;
                }
            }
        }
    }

    if (problem == TriggerMatchStatus::Matched) {
        for (const auto& [tick, typ] : entries) {
            (void)typ;
            if (static_cast<std::int64_t>(tick) >= detail::event_builder::kHbfTicks4ns) {
                problem = TriggerMatchStatus::TriggerOutsideHeartbeat;
                break;
            }
        }
    }
    if (problem == TriggerMatchStatus::Matched) {
        for (std::size_t i = 0; i < slices.size(); ++i) {
            if (!slices[i].within_window(entries[i].first,
                                         opts_.before_ticks_4ns, opts_.after_ticks_4ns)) {
                problem = TriggerMatchStatus::HitOutsideTriggerWindow;
                break;
            }
        }
    }

    if (problem != TriggerMatchStatus::Matched && meta) {
        summary_.unmatched_trigger_words += entries.size();
        summary_.unmatched_meta_groups += 1;
    }

    bool earlier_underflow = false;

    for (std::size_t idx = 0; idx < slices.size(); ++idx) {
        const auto& sl = slices[idx];
        const std::uint64_t ev_idx = emitted_events_++;

        std::uint8_t has_trg = 0;
        std::uint64_t meta_seq = meta ? meta->seq : 0;
        std::uint32_t trg_idx = 0;
        std::uint32_t trg_tick = 0;
        std::uint32_t trg_type = 0;
        std::uint8_t win_flags = 0;
        std::uint32_t st_flags = event_status::kOk;

        if (sl.flagged) st_flags |= event_status::kFlaggedTimeFrame;
        if (sl.word_count == 0) {
            st_flags |= event_status::kEmptyObservation;
            out.provenance.stats.empty_raw_events += 1;
        }

        if (problem == TriggerMatchStatus::Matched) {
            has_trg = 1;
            trg_idx = static_cast<std::uint32_t>(idx);
            trg_tick = entries[idx].first;
            trg_type = entries[idx].second;

            const bool start_cross = (static_cast<std::int64_t>(trg_tick) - opts_.before_ticks_4ns) < 0;
            const bool end_cross = (static_cast<std::int64_t>(trg_tick) + opts_.after_ticks_4ns) >= detail::event_builder::kHbfTicks4ns;
            if (start_cross) win_flags |= window_flag::kBeforeHbf;
            if (end_cross) win_flags |= window_flag::kAfterHbf;
            if (earlier_underflow) win_flags |= window_flag::kEarlierBeforeHbf;

            if (win_flags != 0) st_flags |= event_status::kWindowBoundaryCrossed;
            else out.provenance.stats.window_complete_events += 1;
            out.provenance.stats.trigger_matched_events += 1;

            if (++window_counts_[win_flags] == 1) summary_.trigger_window_flag_counts.emplace(win_flags, 1);
            if (sl.word_count > 0) {
                const std::int64_t lo = *sl.earliest_4ns - static_cast<std::int64_t>(trg_tick);
                const std::int64_t hi = *sl.latest_4ns - static_cast<std::int64_t>(trg_tick);
                if (!summary_.min_hit_minus_trigger_4ns || lo < *summary_.min_hit_minus_trigger_4ns) {
                    summary_.min_hit_minus_trigger_4ns = lo;
                }
                if (!summary_.max_hit_minus_trigger_4ns || hi > *summary_.max_hit_minus_trigger_4ns) {
                    summary_.max_hit_minus_trigger_4ns = hi;
                }
                summary_.checked_data_words += sl.word_count;
            } else {
                summary_.matched_empty_slices += 1;
                if (start_cross) summary_.empty_start_crossings += 1;
                if (end_cross) summary_.empty_end_crossings += 1;
                if (earlier_underflow) summary_.empty_after_earlier_window_underflow += 1;
            }
            earlier_underflow = earlier_underflow || start_cross;

            if (entries.size() > 1) {
                summary_.matched_multi_trigger_slices += 1;
                bool fits_other = false;
                for (std::size_t j = 0; j < entries.size(); ++j) {
                    if (j != idx && sl.within_window(entries[j].first,
                                                     opts_.before_ticks_4ns, opts_.after_ticks_4ns)) {
                        fits_other = true;
                        break;
                    }
                }
                if (fits_other) {
                    summary_.multi_trigger_slices_also_fitting_another_window += 1;
                    if (sl.word_count > 0) {
                        summary_.nonempty_multi_trigger_slices_also_fitting_another_window += 1;
                    }
                }
            }
        } else {
            st_flags |= event_status::kTriggerUnmatched;
        }

        summary_.status_counts[static_cast<std::size_t>(problem)] += 1;
        summary_.slice_frames += 1;

        const auto shb = sl.consensus_heartbeat();
        std::uint32_t raw_ord = 0;

        for (const ParsedBoard& board : sl.boards) {
            out.boards.push_back(ObservedBoard{board.fem_id, board.hb_flags});
            for (RawHit h : board.hits) {
                h.raw_order = raw_ord++;
                out.raw_hits.push_back(h);
            }
        }
        const auto fem = classify_boards(Span<const ObservedBoard>(out.boards).subspan(out.board_offsets.back()), opts_.calib);
        st_flags |= fem.flags;
        out.provenance.stats.total_raw_hits += raw_ord;

        out.event_index.push_back(ev_idx);
        out.run.push_back(current_run_);
        out.frame_seq.push_back(sl.seq);
        out.file_offset.push_back(sl.file_offset);
        out.tf_id.push_back(sl.tf_id);
        out.tf_type.push_back(sl.tf_type);

        out.has_heartbeat.push_back(shb.has_value() ? 1u : 0u);
        out.hbf_id.push_back(shb.value_or(0u));
        out.has_trigger.push_back(has_trg);
        out.meta_frame_seq.push_back(meta_seq);
        out.trigger_index.push_back(trg_idx);
        out.trigger_time_4ns.push_back(trg_tick);
        out.trigger_raw_type.push_back(trg_type);
        out.trigger_window_flags.push_back(win_flags);
        out.trigger_status.push_back(problem);

        out.expected_fem_mask.push_back(fem.expected);
        out.received_fem_mask.push_back(fem.received);
        out.status_flags.push_back(st_flags);
        out.reference_count.push_back(0);

        out.board_offsets.push_back(out.boards.size());
        out.raw_hit_offsets.push_back(out.raw_hits.size());
        out.signal_offsets.push_back(out.signals.size());
        out.plane_hit_offsets.push_back(out.plane_hits.size());
        out.cluster_offsets.push_back(out.clusters.size());
        out.member_offsets.push_back(out.cluster_members.size());
        out.track_offsets.push_back(out.tracks.size());
    }

    if (meta) {
        recycle_frame(std::move(*meta));
        meta.reset();
    }
    for (auto& s : slices) {
        recycle_frame(std::move(s));
    }
    slices.clear();
}

GR_DETAIL_DEF void EventBuilder::process_legacy_or_standalone(const RecordView& rec) {
    const auto k = rec.header.kind;
    if (k == RecordKind::TimeFrameV0 || k == RecordKind::SubTimeFrameV0) {
        summary_.v0_frames += 1;
    }
    if (k == RecordKind::SubTimeFrameV0 || k == RecordKind::SubTimeFrameV1) {
        summary_.standalone_stf_frames += 1;
        const bool v1 = (k == RecordKind::SubTimeFrameV1);
        const auto fem_type = static_cast<std::uint16_t>(read_le<std::uint32_t>(rec.raw_bytes, v1 ? 20 : 16));
        const auto fem_id = read_le<std::uint32_t>(rec.raw_bytes, v1 ? 24 : 20);
        ObservedFemInfo& fstat = get_fem_stat(fem_id);
        if (v1 && rec.payload_bytes.size() >= 16 &&
            read_le<std::uint64_t>(rec.payload_bytes, 0) == magic64_le("HRTBEAT")) {
            for_each_child_record(rec.payload_bytes, rec.file_offset + rec.header.header_length,
                                  opts_.reader.allow_unknown_sized_records,
                                  [&](const RecordView& hb) {
                summary_.total_hbf_frames += 1;
                for (std::size_t p = 0; p + 8 <= hb.payload_bytes.size(); p += 8) {
                    const auto w = read_le<std::uint64_t>(hb.payload_bytes, p);
                    const auto uw = unpack_amaneq_word(w, fem_type);
                    account_raw_word_tag(fstat, uw.tag, fem_type, uw.channel);
                }
            });
        } else {
            for (std::size_t p = 0; p + 8 <= rec.payload_bytes.size(); p += 8) {
                const auto w = read_le<std::uint64_t>(rec.payload_bytes, p);
                const auto uw = unpack_amaneq_word(w, fem_type);
                if (uw.tag == 0x1c) summary_.total_hbf_frames += 1;
                account_raw_word_tag(fstat, uw.tag, fem_type, uw.channel);
            }
        }
        return;
    }
    for_each_child_record(rec.payload_bytes, rec.file_offset + rec.header.header_length,
                          opts_.reader.allow_unknown_sized_records,
                          [&](const RecordView& child) {
        if (child.header.kind == RecordKind::SubTimeFrameV0 ||
            child.header.kind == RecordKind::SubTimeFrameV1) {
            process_legacy_or_standalone(child);
        }
    });
}

GR_DETAIL_DEF void EventBuilder::process_full_tf(const RecordView& rec, EventBatch& out) {
    summary_.full_timeframes += 1;
    const std::uint32_t tf_id = read_le<std::uint32_t>(rec.raw_bytes, 16);
    const std::uint32_t expected_sources = read_le<std::uint32_t>(rec.raw_bytes, 20);

    tf_triggers_.clear();
    std::vector<FullHbfBucket> buckets;
    buckets.reserve(4);
    seen_fems_.clear();
    if (seen_fems_.capacity() < std::min<unsigned>(expected_sources, 64)) {
        seen_fems_.reserve(std::min<unsigned>(expected_sources, 64));
    }

    for_each_child_record(rec.payload_bytes, rec.file_offset + rec.header.header_length,
                          opts_.reader.allow_unknown_sized_records,
                          [&](const RecordView& child) {
        if (child.header.kind == RecordKind::UnknownSized) return;
        if (child.header.kind == RecordKind::FilterLogicV1 || child.header.kind == RecordKind::FilterCoinV0) {
            if (child.header.kind == RecordKind::FilterCoinV0) return;
            for_each_child_record(child.payload_bytes, child.file_offset + child.header.header_length,
                                  opts_.reader.allow_unknown_sized_records,
                                  [&](const RecordView& trg) {
                if (trg.header.kind != RecordKind::TriggerTimeV1 || trg.payload_bytes.size() % 8 != 0) {
                    throw FormatException(ErrorCode::PartialWord, trg.file_offset, "invalid TRGTIME in FULL TF");
                }
                for (std::size_t pos = 0; pos < trg.payload_bytes.size(); pos += 8) {
                    tf_triggers_.emplace_back(read_le<std::uint32_t>(trg.payload_bytes, pos),
                                              read_le<std::uint32_t>(trg.payload_bytes, pos + 4));
                }
            });
            return;
        }
        if (child.header.kind != RecordKind::SubTimeFrameV1 && child.header.kind != RecordKind::SubTimeFrameV0) {
            throw FormatException(ErrorCode::UnknownMagic, child.file_offset, "expected SUBTIME in FULL TF");
        }
        const bool v1 = (child.header.kind == RecordKind::SubTimeFrameV1);
        const std::uint32_t stf_id = read_le<std::uint32_t>(child.raw_bytes, v1 ? 16 : 8);
        const std::uint32_t fem_type_u32 = read_le<std::uint32_t>(child.raw_bytes, v1 ? 20 : 16);
        const std::uint32_t fem_id = read_le<std::uint32_t>(child.raw_bytes, v1 ? 24 : 20);
        if (v1 && stf_id != tf_id) {
            throw FormatException(ErrorCode::ParentIdMismatch, child.file_offset, "SUBTIME id mismatch in FULL TF");
        }
        if (std::find(seen_fems_.begin(), seen_fems_.end(), fem_id) != seen_fems_.end()) {
            throw FormatException(ErrorCode::DuplicateFem, child.file_offset, "duplicate FEM in FULL TF");
        }
        seen_fems_.push_back(fem_id);
        ObservedFemInfo& fstat = get_fem_stat(fem_id);

        auto ingest_hbf_words = [&](ByteSpan payload, std::uint64_t err_off, std::uint32_t fallback_idx) {
            summary_.total_hbf_frames += 1;
            if (payload.size() % 8 != 0) {
                throw FormatException(ErrorCode::PartialWord, err_off, "partial 64-bit word in FULL HBF");
            }
            std::uint32_t hb_num = fallback_idx;
            std::uint16_t hb_fl = 0;
            std::uint64_t d1 = 0, d2 = 0;
            std::size_t word_limit = payload.size();
            const std::uint8_t second_tag =
                detail::event_builder::expected_second_delim_tag(static_cast<std::uint16_t>(fem_type_u32));
            if (payload.size() >= 16 && (payload[payload.size() - 9] >> 2) == 0x1c) {
                const std::uint8_t d2_tag = payload[payload.size() - 1] >> 2;
                if (d2_tag != second_tag) {
                    throw FormatException(ErrorCode::InvalidWordTag,
                                          err_off + payload.size() - 8,
                                          "invalid second heartbeat delimiter word tag in FULL HBF");
                }
                d1 = read_le<std::uint64_t>(payload, payload.size() - 16);
                d2 = read_le<std::uint64_t>(payload, payload.size() - 8);
                const auto dw1 = unpack_amaneq_word(d1, static_cast<std::uint16_t>(fem_type_u32));
                hb_num = dw1.heartbeat;
                hb_fl = dw1.hb_flags;
                word_limit -= 16;
            } else if (payload.size() >= 8 && (payload[payload.size() - 1] >> 2) == 0x1c) {
                d1 = read_le<std::uint64_t>(payload, payload.size() - 8);
                const auto dw1 = unpack_amaneq_word(d1, static_cast<std::uint16_t>(fem_type_u32));
                hb_num = dw1.heartbeat;
                hb_fl = dw1.hb_flags;
                word_limit -= 8;
            }

            const bool has_delim = (d1 != 0);
            if (!has_delim && opts_.hbf_order) {
                throw FormatException(ErrorCode::InvalidRecordLength, err_off, "missing FULL heartbeat delimiter");
            }
            const auto it = std::find_if(buckets.begin(), buckets.end(),
                                         [&](const auto& item) {
                const bool item_has_delim = !item.boards.empty() && (item.boards.front().delim1 != 0);
                return item_has_delim == has_delim && item.hb_id == hb_num;
            });
            auto& bucket = (it == buckets.end()) ? buckets.emplace_back() : *it;
            bucket.hb_id = hb_num;
            bucket.frame_seq = tf_seq_;
            bucket.file_offset = rec.file_offset;
            bucket.tf_id = tf_id;
            bucket.tf_type = rec.header.type_flags;

            if (bucket.find_board(fem_id) != nullptr) {
                throw FormatException(ErrorCode::DuplicateFem, err_off,
                                      "duplicate FEM heartbeat in FULL TF");
            }
            ParsedBoard board = acquire_board();
            board.fem_id = fem_id;
            board.fem_type = static_cast<std::uint16_t>(fem_type_u32);
            board.delim1 = d1;
            board.delim2 = d2;
            board.hb_id = hb_num;
            board.hb_flags = hb_fl;

            board.hits.reserve(word_limit / 8);
            auto unpack = [&](std::uint16_t type) {
                for (std::size_t pos = 0; pos < word_limit; pos += 8) {
                    const std::uint64_t w = read_le<std::uint64_t>(payload, pos);
                    const auto uw = unpack_amaneq_word(w, type);
                    account_raw_word_tag(fstat, uw.tag, type, uw.channel);
                    if (!is_measurement_or_throttle(uw.tag, type)) continue;
                    board.hits.push_back(RawHit{
                        fem_id, type, uw.channel, uw.tag, uw.has_tot, 0, uw.raw_tdc, uw.raw_tot, 0});
                }
            };
            switch (board.fem_type) {
            case 6: unpack(6); break;
            case 5: unpack(5); break;
            case 7: unpack(7); break;
            default: unpack(board.fem_type);
            }
            bucket.boards.push_back(std::move(board));
        };

        if (child.payload_bytes.size() >= 16 &&
            read_le<std::uint64_t>(child.payload_bytes, 0) == magic64_le("HRTBEAT")) {
            std::uint32_t hidx = 0;
            for_each_child_record(child.payload_bytes, child.file_offset + child.header.header_length,
                                  opts_.reader.allow_unknown_sized_records,
                                  [&](const RecordView& hb) {
                if (hb.header.kind != RecordKind::HeartbeatFrameV1) {
                    throw FormatException(ErrorCode::UnknownMagic, hb.file_offset, "expected HRTBEAT in SUBTIME");
                }
                ingest_hbf_words(hb.payload_bytes, hb.file_offset + hb.header.header_length, hidx++);
            });
        } else {
            const ByteSpan body = child.payload_bytes;
            if (body.size() % 8 != 0) {
                throw FormatException(ErrorCode::PartialWord, child.file_offset, "partial 64-bit word in STF");
            }
            std::size_t seg_start = 0;
            std::uint32_t hidx = 0;
            const std::uint8_t next_expected =
                detail::event_builder::expected_second_delim_tag(static_cast<std::uint16_t>(fem_type_u32));
            for (std::size_t p = 0; p < body.size(); p += 8) {
                const std::uint8_t tag = body[p + 7] >> 2;
                if (tag == 0x1c) {
                    if (p + 8 < body.size() && (body[p + 15] >> 2) == next_expected) {
                        p += 8;
                    }
                    ingest_hbf_words(body.subspan(seg_start, p + 8 - seg_start), child.file_offset + seg_start, hidx++);
                    seg_start = p + 8;
                }
            }
            if (seg_start < body.size() || body.empty()) {
                ingest_hbf_words(body.subspan(seg_start), child.file_offset + seg_start, hidx++);
            }
        }
    });

    if (seen_fems_.size() != expected_sources) {
        throw FormatException(ErrorCode::SourceCountMismatch, rec.file_offset,
                              "FULL TF source count mismatch");
    }

    if (!tf_triggers_.empty()) {
        summary_.trigger_words += tf_triggers_.size();
        if (!opts_.full_hw_trigger && !opts_.full_hbf) {
            if (buckets.size() != 1) {
                throw FormatException(ErrorCode::ConfigError, rec.file_offset,
                                      "ambiguous FLTLOGI trigger in multi-HBF FULL TF: specify full_trigger");
            }
            buckets.front().filter_triggers.assign(tf_triggers_.begin(), tf_triggers_.end());
        }
    }
    for (auto& bucket : buckets) {
        const auto hb = bucket.hb_id;
        const bool any_missing_delim = bucket.boards.empty() || std::any_of(
            bucket.boards.begin(), bucket.boards.end(),
            [](const ParsedBoard& b) noexcept { return b.delim1 == 0; });
        HbfGroup group;
        group.full = std::move(bucket);
        if (any_missing_delim) {
            flush_full(out);
            emit_full_hbf(nullptr, *group.full, nullptr, out);
            recycle_full_bucket(std::move(*group.full));
        } else {
            accept_group(hb, std::move(group), out);
        }
    }
}

GR_DETAIL_DEF void EventBuilder::emit_full_hbf(const FullHbfBucket* prev,
                                               const FullHbfBucket& curr,
                                               const FullHbfBucket* next,
                                               EventBatch& out) {
    emit_triggers_.assign(curr.filter_triggers.begin(), curr.filter_triggers.end());
    if (opts_.full_hw_trigger) {
        const ParsedBoard* bptr = curr.find_board(opts_.full_hw_trigger->fem_id);
        if (bptr) {
            for (const auto& h : bptr->hits) {
                if (h.word_tag == 0x0b && h.channel == opts_.full_hw_trigger->channel) {
                    const std::uint32_t t4 = (h.fem_type == 5 || h.fem_type == 7 || h.fem_type == 2)
                                                 ? (h.raw_tdc >> 12)
                                                 : (h.raw_tdc >> 2);
                    emit_triggers_.emplace_back(t4, 0xff000000u);
                }
            }
        }
    }
    const bool single = opts_.full_hbf;
    if (single) emit_triggers_.emplace_back(0, 0);
    if (emit_triggers_.empty()) return;

    const FullHbfBucket* adj_prev = (prev && hb_delta_24(curr.hb_id, prev->hb_id) == 1) ? prev : nullptr;
    const FullHbfBucket* adj_next = (next && hb_delta_24(next->hb_id, curr.hb_id) == 1) ? next : nullptr;
    const FullHbfBucket* epochs[3] = {adj_prev, &curr, adj_next};

    for (std::size_t idx = 0; idx < emit_triggers_.size(); ++idx) {
        const std::uint32_t trg_tick = emit_triggers_[idx].first;
        const std::uint32_t trg_type = emit_triggers_[idx].second;
        const std::int64_t lo = static_cast<std::int64_t>(trg_tick) - opts_.before_ticks_4ns;
        const std::int64_t hi = static_cast<std::int64_t>(trg_tick) + opts_.after_ticks_4ns;

        const int first_ep = (!single && lo < 0) ? 0 : 1;
        const int last_ep = (!single && hi >= detail::event_builder::kHbfTicks4ns) ? 2 : 1;

        std::uint8_t win_flags = 0;
        std::uint32_t st_flags = event_status::kOk;
        if (first_ep == 0 && !epochs[0]) {
            win_flags |= window_flag::kBeforeHbf;
            st_flags |= event_status::kWindowBoundaryCrossed;
        }
        if (last_ep == 2 && !epochs[2]) {
            win_flags |= window_flag::kAfterHbf;
            st_flags |= event_status::kWindowBoundaryCrossed;
        }

        std::uint32_t raw_ord = 0;

        for (std::size_t bidx = 0; bidx < curr.boards.size(); ++bidx) {
            const ParsedBoard& cboard = curr.boards[bidx];
            const std::uint32_t fid = cboard.fem_id;
            out.boards.push_back(ObservedBoard{fid, cboard.hb_flags});

            if (single) {
                const auto start = out.raw_hits.size();
                out.raw_hits.insert(out.raw_hits.end(), cboard.hits.begin(), cboard.hits.end());
                for (std::size_t i = start; i < out.raw_hits.size(); ++i) {
                    out.raw_hits[i].raw_order = raw_ord++;
                }
                continue;
            }
            for (int ep = first_ep; ep <= last_ep; ++ep) {
                if (!epochs[ep]) continue;
                const ParsedBoard* eboard = epochs[ep]->find_board(fid, bidx);
                if (!eboard) {
                    st_flags |= event_status::kMissingFem | event_status::kMissingAdjacentFem;
                    continue;
                }
                const std::int64_t shift = static_cast<std::int64_t>(ep - 1) * detail::event_builder::kHbfTicks4ns;
                for (RawHit h : eboard->hits) {
                    const std::int64_t t4 = shift + static_cast<std::int64_t>(
                                                        (h.fem_type == 5 || h.fem_type == 7 || h.fem_type == 2)
                                                            ? (h.raw_tdc >> 12)
                                                            : (h.raw_tdc >> 2));
                    if (t4 >= lo && t4 <= hi) {
                        h.hb_epoch_offset = static_cast<std::int16_t>(ep - 1);
                        h.raw_order = raw_ord++;
                        out.raw_hits.push_back(h);
                    }
                }
            }
        }
        if (raw_ord == 0) {
            st_flags |= event_status::kEmptyObservation;
            out.provenance.stats.empty_raw_events += 1;
        }
        const auto fem = classify_boards(Span<const ObservedBoard>(out.boards).subspan(out.board_offsets.back()), opts_.calib);
        st_flags |= fem.flags;
        if ((st_flags & event_status::kWindowBoundaryCrossed) == 0) {
            out.provenance.stats.window_complete_events += 1;
        }
        if (!single) out.provenance.stats.trigger_matched_events += 1;
        out.provenance.stats.total_raw_hits += raw_ord;

        const auto status = single ? TriggerMatchStatus::UnverifiedStandalone : TriggerMatchStatus::FullWindow;
        summary_.full_events += 1;
        summary_.status_counts[static_cast<std::size_t>(status)] += 1;
        if (++window_counts_[win_flags] == 1) summary_.trigger_window_flag_counts.emplace(win_flags, 1);

        const std::uint64_t ev_idx = emitted_events_++;
        out.event_index.push_back(ev_idx);
        out.run.push_back(current_run_);
        out.frame_seq.push_back(curr.frame_seq);
        out.file_offset.push_back(curr.file_offset);
        out.tf_id.push_back(curr.tf_id);
        out.tf_type.push_back(curr.tf_type);

        const bool all_have_delim = !curr.boards.empty() && std::all_of(
            curr.boards.begin(), curr.boards.end(),
            [](const ParsedBoard& b) noexcept { return b.delim1 != 0; });
        out.has_heartbeat.push_back(all_have_delim ? 1u : 0u);
        out.hbf_id.push_back(all_have_delim ? curr.hb_id : 0u);
        out.has_trigger.push_back(single ? 0u : 1u);
        out.meta_frame_seq.push_back(curr.frame_seq);
        out.trigger_index.push_back(static_cast<std::uint32_t>(idx));
        out.trigger_time_4ns.push_back(trg_tick);
        out.trigger_raw_type.push_back(trg_type);
        out.trigger_window_flags.push_back(win_flags);
        out.trigger_status.push_back(status);

        out.expected_fem_mask.push_back(fem.expected);
        out.received_fem_mask.push_back(fem.received);
        out.status_flags.push_back(st_flags);
        out.reference_count.push_back(0);

        out.board_offsets.push_back(out.boards.size());
        out.raw_hit_offsets.push_back(out.raw_hits.size());
        out.signal_offsets.push_back(out.signals.size());
        out.plane_hit_offsets.push_back(out.plane_hits.size());
        out.cluster_offsets.push_back(out.clusters.size());
        out.member_offsets.push_back(out.cluster_members.size());
        out.track_offsets.push_back(out.tracks.size());
    }
}

GR_DETAIL_DEF EventBatch build_events_from_file(const std::filesystem::path& path,
                                                EventBuilderOptions opts,
                                                std::size_t chunk_bytes) {
    if (is_grd_file(path)) {
        EventBatch out;
        (void)stream_grd_events(
            path,
            std::numeric_limits<std::size_t>::max() / 2,
            [&](EventBatch& mb) {
                if (!out.num_events()) {
                    out = std::move(mb);
                    return;
                }
                for (std::size_t i = 0; i < mb.num_events(); ++i) {
                    detail::storage::copy_single_event(mb, i, mb.event_index[i], out);
                }
                out.provenance.stats.input_events = out.num_events();
                out.provenance.stats.total_raw_hits = out.raw_hits.size();
            },
            opts.calib,
            false);
        return out;
    }

    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw FormatException(ErrorCode::IoError, 0, "cannot open input file: " + path.string());
    }

    std::array<std::uint8_t, 8> probe{};
    in.read(reinterpret_cast<char*>(probe.data()), 8);
    const auto probed = static_cast<std::size_t>(in.gcount());
    const bool is_grraw = (probed == 8 && read_le<std::uint64_t>(probe, 0) == magic64_le("GRRAW001"));
    in.close();

    if (is_grraw) {
        EventBatch batch;
        batch.provenance.source_identifier = path.filename().string();
        EventBuilder builder(opts);
        (void)stream_records_auto(
            path, [&](const RecordView& r) { builder.accept_record(r, batch); }, opts.reader);
        builder.finish(batch);
        return batch;
    }

    if (chunk_bytes == 0) chunk_bytes = 1024 * 1024;
    std::ifstream raw_in;
    raw_in.rdbuf()->pubsetbuf(nullptr, 0);
    raw_in.open(path, std::ios::binary);
    if (!raw_in) {
        throw FormatException(ErrorCode::IoError, 0, "cannot open input file: " + path.string());
    }
    EventBatch batch;
    batch.provenance.source_identifier = path.filename().string();
    EventBuilder builder(opts);
    std::vector<std::uint8_t> buf(chunk_bytes);
    while (raw_in) {
        raw_in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        const auto got = static_cast<std::size_t>(raw_in.gcount());
        if (got > 0) {
            builder.feed_bytes(ByteSpan(buf.data(), got), batch);
        }
    }
    if (raw_in.bad()) {
        throw FormatException(ErrorCode::IoError, 0, "I/O error reading " + path.string());
    }
    builder.finish(batch);
    return batch;
}

} // namespace gr
