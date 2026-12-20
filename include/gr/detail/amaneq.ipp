#pragma once

#ifndef GR_DETAIL_DEF
#define GR_DETAIL_DEF
#endif

#include "../amaneq.hpp"
#include "sha256.hpp"

#include <cstdio>
#include <iomanip>
#include <set>
#include <sstream>

namespace gr {

GR_DETAIL_DEF void RoleBudget::add_header(const char* kind_name, std::uint64_t nbytes) {
    headers += nbytes;
    total_bytes += nbytes;
    header_bytes_by_kind[kind_name] += nbytes;
    record_counts_by_kind[kind_name] += 1;
}

GR_DETAIL_DEF void RoleBudget::add_tag(std::uint8_t tag, std::uint64_t count) {
    words_by_tag[tag] += count;
    const std::uint64_t nb = 8 * count;
    total_bytes += nb;
    switch (classify_amaneq_tag(tag, 5)) {
    case AmaneqWordClass::TdcLeading: tdc_leading += nb; break;
    case AmaneqWordClass::TdcTrailing: tdc_trailing += nb; break;
    case AmaneqWordClass::HeartbeatDelimiter: heartbeat_delimiter += nb; break;
    case AmaneqWordClass::Throttling: throttling += nb; break;
    case AmaneqWordClass::Unclassified: unclassified_words += nb; break;
    }
}

namespace detail::amaneq {

inline std::string hex_fem_key(std::uint32_t fem_id, std::uint32_t fem_type) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%08x/type%u", fem_id, fem_type);
    return std::string(buf);
}

} // namespace detail::amaneq

GR_DETAIL_DEF FrameBudgetReport inspect_frame_budget(const std::filesystem::path& path) {
    FrameBudgetReport rep{};
    rep.file = path.string();
    rep.roles["file"] = RoleBudget{};

    Sha256 hasher;

    read_record_file(path, [&](const RecordView& top) {
        hasher.update(top.raw_bytes);
        rep.bytes += top.raw_bytes.size();

        const auto k = top.header.kind;
        if (k == RecordKind::FileSinkHeaderV1 || k == RecordKind::FileSinkTrailerV1) {
            if (top.header.header_length < 304) {
                throw FormatException(ErrorCode::ShortHeader, top.file_offset,
                                      "framed v1 FileSink header/trailer < 304 bytes");
            }
            rep.roles["file"].add_header(record_kind_name(k), top.header.header_length);
            if (k == RecordKind::FileSinkHeaderV1) {
                rep.run = read_le<std::uint64_t>(top.raw_bytes, 24);
            }
            return;
        }
        if (k != RecordKind::TimeFrameV1) {
            throw FormatException(ErrorCode::UnknownMagic, top.file_offset,
                                  "frame_budget expects v1 TIMEFRM records");
        }

        const unsigned role_num = tf_role(top.header.type_flags);
        if (role_num > 2) {
            throw FormatException(ErrorCode::UnknownMagic, top.file_offset,
                                  "unknown TF role " + std::to_string(role_num));
        }
        const std::string role = tf_role_name(top.header.type_flags);
        RoleBudget& budget = rep.roles[role];
        rep.timeframe_types[top.header.type_flags] += 1;
        budget.add_header("TIMEFRM", top.header.header_length);

        const std::uint32_t frame_id = read_le<std::uint32_t>(top.raw_bytes, 16);
        const std::uint32_t expected_sources = read_le<std::uint32_t>(top.raw_bytes, 20);
        std::set<std::uint32_t> fem_ids;

        for_each_child_record(top.payload_bytes, top.file_offset + top.header.header_length, false,
                              [&](const RecordView& child) {
            budget.add_header(record_kind_name(child.header.kind), child.header.header_length);
            if (child.header.kind == RecordKind::FilterLogicV1) {
                const std::uint32_t flt_id = read_le<std::uint32_t>(child.raw_bytes, 16);
                const std::uint32_t expected_trg = read_le<std::uint32_t>(child.raw_bytes, 20);
                if (flt_id != frame_id) {
                    throw FormatException(ErrorCode::ParentIdMismatch, child.file_offset,
                                          "FLTLOGI id differs from TF id");
                }
                std::uint64_t trg_bytes = 0;
                for_each_child_record(child.payload_bytes, child.file_offset + child.header.header_length, false,
                                      [&](const RecordView& trg) {
                    if (trg.header.kind != RecordKind::TriggerTimeV1) {
                        throw FormatException(ErrorCode::UnknownMagic, trg.file_offset,
                                              "expected TRGTIME inside FLTLOGI");
                    }
                    if (trg.payload_bytes.size() % 8 != 0) {
                        throw FormatException(ErrorCode::PartialWord, trg.file_offset + trg.header.header_length,
                                              "partial 64-bit trigger entry");
                    }
                    budget.add_header("TRGTIME", trg.header.header_length);
                    trg_bytes += trg.payload_bytes.size();
                });
                if (trg_bytes / 8 != expected_trg) {
                    throw FormatException(ErrorCode::FilterCountMismatch, child.file_offset,
                                          "FLTLOGI trigger count disagrees with TRGTIME payload");
                }
                budget.trigger_times += trg_bytes;
                budget.total_bytes += trg_bytes;
            } else if (child.header.kind == RecordKind::SubTimeFrameV1) {
                const std::uint32_t stf_id = read_le<std::uint32_t>(child.raw_bytes, 16);
                const std::uint32_t fem_type = read_le<std::uint32_t>(child.raw_bytes, 20);
                const std::uint32_t fem_id = read_le<std::uint32_t>(child.raw_bytes, 24);
                if (stf_id != frame_id) {
                    throw FormatException(ErrorCode::ParentIdMismatch, child.file_offset,
                                          "SUBTIME id differs from TF id");
                }
                if (fem_type != 5 && fem_type != 6 && fem_type != 7) {
                    throw FormatException(ErrorCode::UnsupportedFemType, child.file_offset,
                                          "unsupported AMANEQ FEM type " + std::to_string(fem_type));
                }
                if (!fem_ids.insert(fem_id).second) {
                    throw FormatException(ErrorCode::DuplicateFem, child.file_offset,
                                          "duplicate SUBTIME for FEM");
                }
                SourceStats& sstats = rep.sources_by_role[role][detail::amaneq::hex_fem_key(fem_id, fem_type)];
                sstats.subframes += 1;

                for_each_child_record(child.payload_bytes, child.file_offset + child.header.header_length, false,
                                      [&](const RecordView& hb) {
                    if (hb.header.kind != RecordKind::HeartbeatFrameV1) {
                        throw FormatException(ErrorCode::UnknownMagic, hb.file_offset,
                                              "expected HRTBEAT inside SUBTIME");
                    }
                    budget.add_header("HRTBEAT", hb.header.header_length);
                    const ByteSpan payload = hb.payload_bytes;
                    if (payload.size() % 8 != 0) {
                        throw FormatException(ErrorCode::PartialWord, hb.file_offset + hb.header.header_length,
                                              "partial 64-bit AMANEQ word");
                    }
                    std::size_t stop = payload.size();
                    const bool terminal_pair =
                        (stop >= 16 && (payload[stop - 9] >> 2) == 0x1c && (payload[stop - 1] >> 2) == 0x1e);
                    if (terminal_pair) {
                        budget.add_tag(0x1c, 1);
                        budget.add_tag(0x1e, 1);
                        stop -= 16;
                    } else {
                        sstats.without_terminal_delimiter_pair += 1;
                    }
                    std::uint64_t leading = 0, trailing = 0;
                    for (std::size_t pos = 0; pos < stop; pos += 8) {
                        const std::uint8_t tag = payload[pos + 7] >> 2;
                        budget.add_tag(tag, 1);
                        if (tag == 0x0b) ++leading;
                        else if (tag == 0x0d) ++trailing;
                    }
                    sstats.leading += leading;
                    sstats.trailing += trailing;
                    sstats.heartbeats += 1;
                    if (leading + trailing == 0) sstats.without_tdc += 1;
                });
            } else {
                throw FormatException(ErrorCode::UnknownMagic, child.file_offset,
                                      "unexpected child record inside TIMEFRM");
            }
        });

        if (fem_ids.size() != expected_sources) {
            throw FormatException(ErrorCode::SourceCountMismatch, top.file_offset,
                                  "TF source count differs from SUBTIME records");
        }
    });

    rep.sha256 = hasher.finalize_hex();
    for (const auto& [rname, rb] : rep.roles) {
        (void)rname;
        rep.all.total_bytes += rb.total_bytes;
        rep.all.headers += rb.headers;
        rep.all.trigger_times += rb.trigger_times;
        rep.all.heartbeat_delimiter += rb.heartbeat_delimiter;
        rep.all.tdc_leading += rb.tdc_leading;
        rep.all.tdc_trailing += rb.tdc_trailing;
        rep.all.throttling += rb.throttling;
        rep.all.unclassified_words += rb.unclassified_words;
    }
    if (rep.all.total_bytes != rep.bytes) {
        throw std::runtime_error("byte accounting mismatch in inspect_frame_budget");
    }
    return rep;
}

GR_DETAIL_DEF std::string FrameBudgetReport::to_tsv(bool include_header) const {
    std::ostringstream os;
    if (include_header) {
        os << "file\trun\trole\tbytes\theaders\theader_%\tdelimiters\ttrigger_time\tleading\ttrailing\tthrottling\tunclassified\n";
    }
    auto emit_row = [&](const std::string& rname, const RoleBudget& b) {
        const double pct = b.total_bytes ? (100.0 * static_cast<double>(b.headers) / static_cast<double>(b.total_bytes)) : 0.0;
        os << file << '\t' << run << '\t' << rname << '\t' << b.total_bytes << '\t' << b.headers << '\t'
           << std::fixed << std::setprecision(3) << pct << '\t'
           << b.heartbeat_delimiter << '\t' << b.trigger_times << '\t'
           << b.tdc_leading << '\t' << b.tdc_trailing << '\t'
           << b.throttling << '\t' << b.unclassified_words << '\n';
    };
    for (const char* r : {"file", "META", "SLICE", "FULL"}) {
        const auto it = roles.find(r);
        if (it != roles.end()) emit_row(r, it->second);
    }
    emit_row("ALL", all);
    return os.str();
}

} // namespace gr
