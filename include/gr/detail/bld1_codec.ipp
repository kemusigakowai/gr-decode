#pragma once

#ifndef GR_DETAIL_DEF
#define GR_DETAIL_DEF
#endif

#include "../bld1.hpp"
#include "../endian.hpp"
#include "../storage.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace gr {
namespace detail::bld1_codec {

inline void require_bld(bool ok, const std::string& msg) {
    if (!ok) throw std::runtime_error("BLD1 error: " + msg);
}

// Tamii V1190 32-bit word layout inside region 0x1: two big-endian 16-bit words,
// low 16-bit word first, high 16-bit word second.
inline void append_v1190_word(std::vector<std::uint8_t>& out, std::uint32_t w) {
    append_be<std::uint16_t>(out, static_cast<std::uint16_t>(w & 0xffffu));
    append_be<std::uint16_t>(out, static_cast<std::uint16_t>((w >> 16) & 0xffffu));
}

inline constexpr std::uint16_t kWsanaFieldPla = 28780u;    // FIELD_PLA ('pl')
inline constexpr std::uint16_t kWsanaFieldGvNew = 26486u;  // FIELD_GV_NEW ('gv')
inline constexpr std::uint8_t kWsanaPlaGeo = 30u;          // PLA_V1190_GEO
inline constexpr std::uint32_t kWsanaPlaRefCh = 15u;       // v1190_ref_ch[30]
inline constexpr std::uint32_t kWsanaPlaNormalEvtCh = 31u; // AnaV1190inpreg -> vme_inp[15]=0
inline constexpr std::uint32_t kWsanaVdcRefCh1 = 112u;     // v1190_ref_ch[0..7]
inline constexpr std::uint32_t kWsanaVdcRefCh2 = 127u;     // AnaV1190Ref check channel
inline constexpr std::size_t kWsanaMaxMulti = 2;           // V1190_MAX_MULTI in wsana/moduledata.h

struct Bld1Region {
    std::uint8_t region_id{0x1u};
    std::vector<std::uint8_t> payload;
};

struct Bld1Field {
    std::uint16_t field_id{0};
    std::vector<Bld1Region> regions;
};

struct Bld1Event {
    std::uint16_t event_id{0};
    std::uint16_t event_number{0};
    std::vector<Bld1Field> fields;
};

struct Bld1Block {
    std::array<std::uint8_t, 32> envelope_header{};
    std::array<std::uint8_t, 16> block_header{};
    std::uint16_t block_id{0};
    std::uint16_t block_number{0};
    bool is_data_block{true};
    bool has_trailer{true};
    std::vector<std::uint8_t> raw_comment_or_payload;
    std::vector<Bld1Event> events;
};

inline int wsana_gr_get_plane(int geo, int /*ch*/) noexcept {
    if (geo >= 0 && geo < 8) return geo / 2; // 0:X1, 1:U1, 2:X2, 3:U2
    return -1;
}

inline int wsana_gr_get_wire(int geo, int ch) noexcept {
    if (geo == 0 || geo == 4) {
        if (ch >= 0 && ch <= 15) return ch;
        if (ch >= 16 && ch <= 31) return ch + 16;
        if (ch >= 32 && ch <= 47) return ch - 16;
        if (ch >= 48 && ch <= 63) return ch;
        if (ch >= 64 && ch <= 79) return ch;
        if (ch >= 80 && ch <= 95) return ch + 16;
        return -1;
    }
    if (geo == 1 || geo == 5) {
        if (ch >= 0 && ch <= 15) return ch + 80;
        if (ch >= 16 && ch <= 31) return ch + 96;
        if (ch >= 32 && ch <= 47) return ch + 96;
        if (ch >= 48 && ch <= 63) return ch + 112;
        if (ch >= 64 && ch <= 79) return ch + 80;
        if (ch >= 80 && ch <= 95) return ch + 96;
        return -1;
    }
    if (geo == 2 || geo == 6) {
        if (ch >= 0 && ch <= 15) return ch + 16;
        if (ch >= 16 && ch <= 31) return ch + 32;
        if (ch >= 32 && ch <= 47) return ch;
        if (ch >= 48 && ch <= 63) return ch + 16;
        if (ch >= 64 && ch <= 79) return ch + 16;
        if (ch >= 80 && ch <= 95) return ch + 32;
        if (ch >= 96 && ch <= 111) return ch - 96;
        return -1;
    }
    if (geo == 3 || geo == 7) {
        if (ch >= 0 && ch <= 15) return ch + 96;
        if (ch >= 16 && ch <= 31) return ch + 112;
        if (ch >= 32 && ch <= 47) return ch + 112;
        if (ch >= 48 && ch <= 63) return ch + 128;
        if (ch >= 64 && ch <= 79) return ch + 96;
        if (ch >= 80 && ch <= 95) return ch + 112;
        return -1;
    }
    return -1;
}

struct InverseTable {
    // [plane 0..3][wire 0..207] -> {geo, ch} or {-1, -1}
    std::array<std::array<std::pair<int, int>, 208>, 4> table{};
    InverseTable() {
        for (auto& pl : table) {
            pl.fill({-1, -1});
        }
        for (int geo = 0; geo < 8; ++geo) {
            for (int ch = 0; ch < 112; ++ch) {
                const int pl = wsana_gr_get_plane(geo, ch);
                const int w = wsana_gr_get_wire(geo, ch);
                if (pl >= 0 && pl < 4 && w >= 0 && w < 208) {
                    table[static_cast<std::size_t>(pl)][static_cast<std::size_t>(w)] = {geo, ch};
                }
            }
        }
    }
};

inline constexpr long long kV1190MaxTick = (1ll << 19) - 1; // 524287

inline long long clamp_v1190_tick(long long tick, std::uint64_t& overflow_counter) noexcept {
    if (tick < 0 || tick > kV1190MaxTick) {
        ++overflow_counter;
        return std::max(0ll, std::min<long long>(tick, kV1190MaxTick));
    }
    return tick;
}

inline long long safe_lead_tick_from_rel_ns(double rel_ns, std::uint64_t& overflow_counter) noexcept {
    const double scaled = rel_ns * 10.0;
    const double min_delta = -static_cast<double>(kWsanaRefTick);
    const double max_delta = static_cast<double>(kV1190MaxTick) - static_cast<double>(kWsanaRefTick);
    if (!std::isfinite(scaled)) {
        ++overflow_counter;
        return (scaled < 0.0) ? 0ll : kV1190MaxTick;
    }
    if (scaled < min_delta) {
        ++overflow_counter;
        return 0ll;
    }
    if (scaled > max_delta) {
        ++overflow_counter;
        return kV1190MaxTick;
    }
    return clamp_v1190_tick(kWsanaRefTick + std::llround(scaled), overflow_counter);
}

inline long long safe_trail_tick(long long lead_ticks,
                                 double tot_ns,
                                 std::uint64_t& overflow_counter) noexcept {
    long long tot_ticks = 10ll;
    bool tot_clamped = false;
    if (std::isfinite(tot_ns) && tot_ns > 0.0) {
        const double scaled = tot_ns * 10.0;
        if (!std::isfinite(scaled) || scaled > static_cast<double>(kV1190MaxTick)) {
            tot_ticks = kV1190MaxTick;
            tot_clamped = true;
        } else if (scaled < 1.0) {
            tot_ticks = 1ll;
        } else {
            tot_ticks = std::max(1ll, std::min<long long>(std::llround(scaled), kV1190MaxTick));
        }
    }
    const long long sum = lead_ticks + tot_ticks;
    if (sum < 0 || sum > kV1190MaxTick) {
        return clamp_v1190_tick(sum, overflow_counter);
    }
    if (tot_clamped) ++overflow_counter;
    return sum;
}

inline Bld1Block make_ver4_run_comment_block(std::uint32_t seq_num,
                                              std::uint64_t run,
                                              std::uint32_t unixtime,
                                              const std::string& comment_ascii) {
    Bld1Block blk{};
    blk.is_data_block = false;
    blk.block_id = 0x0f01u;
    blk.block_number = 0;
    blk.has_trailer = false;

    // 140-byte Ver 4.0 RunComment.
    std::vector<std::uint8_t> rc;
    rc.reserve(140);
    append_be<std::uint16_t>(rc, 0x0400u);     // ComVar4_0
    append_be<std::uint16_t>(rc, 0u);          // res1
    append_be<std::uint32_t>(rc, 0x01020304u); // byte order tag
    append_be<std::uint32_t>(rc, unixtime);
    append_be<std::uint16_t>(rc, static_cast<std::uint16_t>(run & 0xffffu));
    append_be<std::uint16_t>(rc, 0u);          // res2
    // MaxComLen = 124 bytes; wsana::strncpy_uchida reads dst[i] = src[i*2 + 1].
    std::array<std::uint8_t, 124> com{};
    const std::size_t max_chars = std::min<std::size_t>(61, comment_ascii.size());
    for (std::size_t i = 0; i < max_chars; ++i) {
        com[i * 2 + 1] = static_cast<std::uint8_t>(comment_ascii[i]);
    }
    rc.insert(rc.end(), com.begin(), com.end());
    blk.raw_comment_or_payload = std::move(rc);

    // Ver 4.0 BlkHeader (blockSize = 0xfff0, blockSize32_l = 70 halfwords, blockSize32_u = 0).
    std::vector<std::uint8_t> bh;
    bh.reserve(16);
    append_be<std::uint16_t>(bh, 0xffffu);
    append_be<std::uint16_t>(bh, 8u);
    append_be<std::uint16_t>(bh, 0x0f01u);
    append_be<std::uint16_t>(bh, 0xfff0u);
    append_be<std::uint16_t>(bh, 0u);
    append_be<std::uint16_t>(bh, 0u);
    append_be<std::uint16_t>(bh, 70u);
    append_be<std::uint16_t>(bh, 0u);
    std::copy(bh.begin(), bh.end(), blk.block_header.begin());

    blk.envelope_header.fill(0);
    blk.envelope_header[0] = 'B';
    blk.envelope_header[1] = 'L';
    blk.envelope_header[2] = 'D';
    blk.envelope_header[3] = '1';
    blk.envelope_header[4] = static_cast<std::uint8_t>((seq_num >> 24) & 0xffu);
    blk.envelope_header[5] = static_cast<std::uint8_t>((seq_num >> 16) & 0xffu);
    blk.envelope_header[6] = static_cast<std::uint8_t>((seq_num >> 8) & 0xffu);
    blk.envelope_header[7] = static_cast<std::uint8_t>(seq_num & 0xffu);
    blk.envelope_header[15] = 32u; // hsize = 32
    return blk;
}

struct Bld1EncodeScratch {
    std::vector<std::uint32_t> pla_words;
    std::array<std::vector<std::uint32_t>, 8> vdc_words_by_geo;
    std::vector<Bld1Region> region_pool;
    std::vector<std::uint8_t> inner_body;
    std::vector<std::uint8_t> ev_body;
    std::vector<std::uint8_t> fld_body;
    std::vector<std::uint8_t> block_bytes;
};

struct WriterImpl {
    Bld1Block cur_block{};
    std::size_t cur_block_est_bytes{0};
    Bld1EncodeScratch scratch{};

    WriterImpl() {
        cur_block.is_data_block = true;
        cur_block.block_id = 0x0000u;
        cur_block.block_number = 1;
        cur_block.has_trailer = true;
    }
};

inline Bld1Region acquire_region(Bld1EncodeScratch& sc) {
    if (!sc.region_pool.empty()) {
        Bld1Region r = std::move(sc.region_pool.back());
        sc.region_pool.pop_back();
        r.region_id = 0x1u;
        r.payload.clear();
        return r;
    }
    Bld1Region r{};
    r.region_id = 0x1u;
    return r;
}

inline void serialize_and_write_block(std::ofstream& out,
                                      const Bld1Block& blk,
                                      Bld1EncodeScratch& sc) {
    auto& inner_body = sc.inner_body;
    auto& ev_body = sc.ev_body;
    auto& fld_body = sc.fld_body;
    auto& block_bytes = sc.block_bytes;

    inner_body.clear();
    if (!blk.is_data_block) {
        inner_body = blk.raw_comment_or_payload;
    } else {
        for (const auto& ev : blk.events) {
            ev_body.clear();
            for (const auto& fld : ev.fields) {
                fld_body.clear();
                for (const auto& reg : fld.regions) {
                    require_bld(reg.payload.size() % 2 == 0 && (reg.payload.size() / 2) <= 0x0fffu,
                                "region payload must be 16-bit aligned and <= 4095 words");
                    const std::uint16_t desc = static_cast<std::uint16_t>(
                        (static_cast<unsigned>(reg.region_id & 0x0fu) << 12) |
                        static_cast<unsigned>(reg.payload.size() / 2));
                    append_be<std::uint16_t>(fld_body, desc);
                    fld_body.insert(fld_body.end(), reg.payload.begin(), reg.payload.end());
                }
                require_bld((fld_body.size() / 2) <= 0xffffu, "BLD1 field exceeds 16-bit word limit");
                append_be<std::uint16_t>(ev_body, 0xffcfu);
                append_be<std::uint16_t>(ev_body, 4u);
                append_be<std::uint16_t>(ev_body, fld.field_id);
                append_be<std::uint16_t>(ev_body, static_cast<std::uint16_t>(fld_body.size() / 2));
                ev_body.insert(ev_body.end(), fld_body.begin(), fld_body.end());
            }
            require_bld((ev_body.size() / 2) <= 0xffffu, "BLD1 event exceeds 16-bit word limit");
            append_be<std::uint16_t>(inner_body, 0xffdfu);
            append_be<std::uint16_t>(inner_body, 6u);
            append_be<std::uint16_t>(inner_body, ev.event_id);
            append_be<std::uint16_t>(inner_body, static_cast<std::uint16_t>(ev_body.size() / 2));
            append_be<std::uint16_t>(inner_body, ev.event_number);
            append_be<std::uint16_t>(inner_body, static_cast<std::uint16_t>(ev.fields.size()));
            inner_body.insert(inner_body.end(), ev_body.begin(), ev_body.end());
        }
        if (blk.has_trailer) {
            append_be<std::uint16_t>(inner_body, 0xffefu);
            append_be<std::uint16_t>(inner_body, 2u);
        }
    }

    const std::size_t data_words = inner_body.size() / 2;
    require_bld(data_words <= 0xffffffffull, "MT block body exceeds 32-bit word limit");

    block_bytes.clear();
    if (block_bytes.capacity() < 16 + inner_body.size()) {
        block_bytes.reserve(16 + inner_body.size());
    }
    if (blk.block_header[0] == 0xffu && blk.block_header[1] == 0xffu) {
        block_bytes.insert(block_bytes.end(), blk.block_header.begin(), blk.block_header.end());
    } else {
        // Ver 4.0 BlkHeader (blockSize = 0xfff0, 32-bit halfword count in blockSize32_l/u).
        append_be<std::uint16_t>(block_bytes, 0xffffu);
        append_be<std::uint16_t>(block_bytes, 8u);
        append_be<std::uint16_t>(block_bytes, blk.block_id);
        append_be<std::uint16_t>(block_bytes, 0xfff0u);
        append_be<std::uint16_t>(block_bytes, blk.block_number);
        append_be<std::uint16_t>(block_bytes,
                                 static_cast<std::uint16_t>(blk.is_data_block ? blk.events.size() : 0));
        append_be<std::uint16_t>(block_bytes, static_cast<std::uint16_t>(data_words & 0xffffu));
        append_be<std::uint16_t>(block_bytes,
                                 static_cast<std::uint16_t>((data_words >> 16) & 0xffffu));
    }
    block_bytes.insert(block_bytes.end(), inner_body.begin(), inner_body.end());

    std::array<std::uint8_t, 32> env = blk.envelope_header;
    if (env[0] != 0x42 || env[1] != 0x4c || env[2] != 0x44 || env[3] != 0x31) {
        env.fill(0);
        env[0] = 'B';
        env[1] = 'L';
        env[2] = 'D';
        env[3] = '1';
        env[15] = 32u; // hsize = 32 bytes
    }
    const auto bsize = static_cast<std::uint32_t>(block_bytes.size());
    env[8] = static_cast<std::uint8_t>((bsize >> 24) & 0xffu);
    env[9] = static_cast<std::uint8_t>((bsize >> 16) & 0xffu);
    env[10] = static_cast<std::uint8_t>((bsize >> 8) & 0xffu);
    env[11] = static_cast<std::uint8_t>(bsize & 0xffu);

    out.write(reinterpret_cast<const char*>(env.data()), static_cast<std::streamsize>(env.size()));
    out.write(reinterpret_cast<const char*>(block_bytes.data()),
              static_cast<std::streamsize>(block_bytes.size()));
    require_bld(bool(out), "I/O error writing BLD1 block");
}

inline void encode_one_calibrated_event_to_bld1(const EventBatch& batch,
                                                std::size_t ev,
                                                const DetectorCalib& calib,
                                                const BldExportOptions& opts,
                                                BldConversionReport& rep,
                                                std::size_t& ev_bytes_out,
                                                Bld1EncodeScratch& sc,
                                                Bld1Event& bev) {
    bev.fields.clear();
    bev.event_id = 0;

    const auto& starts = calib.plane_wire_starts;
    ++rep.input_events;

    if (!calib.fem_channels.empty()) {
        for (const auto& rh : batch.event_raw_hits(ev)) {
            if (rh.word_tag == 0x0b && calib.lookup_channel(rh.fem_id, rh.channel) == nullptr) {
                ++rep.unmapped_raw_hits;
            }
        }
    }

    // Determine event PL reference time (first PlasticStraight L/R coincidence).
    const auto sigs = batch.event_signals(ev);
    double pl_ref_ns = 0.0;
    bool found_pl_ref = false;
    for (const auto& l : sigs) {
        if (l.category != signal_cat::kPlasticStraight || l.detector_id != calib.pl_ref_left_id ||
            !std::isfinite(l.time_ns)) {
            continue;
        }
        for (const auto& r : sigs) {
            if (r.category == signal_cat::kPlasticStraight && r.detector_id == calib.pl_ref_right_id &&
                std::isfinite(r.time_ns) &&
                std::abs(l.time_ns - r.time_ns) <= calib.pl_coincidence_ns) {
                pl_ref_ns = 0.5 * (l.time_ns + r.time_ns);
                found_pl_ref = true;
                break;
            }
        }
        if (found_pl_ref) break;
    }

    if (!found_pl_ref) {
        ++rep.missing_reference_events;
        if (opts.fail_on_missing_reference) {
            throw std::runtime_error("BLD1 conversion failed: event " +
                                     std::to_string(batch.event_index[ev]) +
                                     " lacks required PL reference time");
        }
    }

    // 1. FIELD_PLA (fieldID = 28780, region 0x1, V1190 GEO = 30).
    // Always emit reference words (ch 15, ch 31 = kWsanaRefTick) to preserve 1-to-1 event alignment.
    auto& pla_words = sc.pla_words;
    pla_words.clear();
    pla_words.push_back((kWsanaPlaRefCh << 19) | static_cast<std::uint32_t>(kWsanaRefTick));
    pla_words.push_back((kWsanaPlaNormalEvtCh << 19) | static_cast<std::uint32_t>(kWsanaRefTick));
    rep.v1190_leading_words += 2;

    if (!found_pl_ref) {
        // Without a reference plastic time, emit ONLY the FIELD_PLA reference words:
        // no VDC, PLA, or RF hit words are emitted (prevents 19-bit saturation & fake coincidences).
        Bld1Field fld_pla{};
        fld_pla.field_id = kWsanaFieldPla;
        Bld1Region reg = acquire_region(sc);
        reg.region_id = 0x1u;
        reg.payload.reserve((pla_words.size() + 2) * 4);
        append_v1190_word(reg.payload, (0x08u << 27) | kWsanaPlaGeo);
        for (std::uint32_t w : pla_words) append_v1190_word(reg.payload, w);
        append_v1190_word(reg.payload, (0x10u << 27) | kWsanaPlaGeo);
        ev_bytes_out = 24 + reg.payload.size();
        fld_pla.regions.push_back(std::move(reg));
        bev.fields.push_back(std::move(fld_pla));
        return;
    }

    std::array<std::size_t, 16> pla_ch_multi{};
    for (const auto& sig : sigs) {
        std::uint32_t target_ch = 0xffffffffu;
        if (sig.category == signal_cat::kPlasticStraight && sig.detector_id >= 0 && sig.detector_id < 6) {
            target_ch = static_cast<std::uint32_t>(sig.detector_id);
        } else if (sig.category == signal_cat::kRf && sig.detector_id >= 0 && sig.detector_id < 3) {
            target_ch = 8u + static_cast<std::uint32_t>(sig.detector_id);
        }
        if (target_ch >= 15u || pla_ch_multi[target_ch] >= kWsanaMaxMulti) continue;
        if (!std::isfinite(sig.time_ns)) continue;
        ++pla_ch_multi[target_ch];

        const double rel_ns = sig.time_ns - pl_ref_ns;
        const long long lead_ticks = safe_lead_tick_from_rel_ns(rel_ns, rep.clamped_tdc_overflows);
        pla_words.push_back((target_ch << 19) | static_cast<std::uint32_t>(lead_ticks));
        ++rep.v1190_leading_words;

        if (opts.synthesize_trailing_from_tot) {
            const long long trail_ticks = safe_trail_tick(lead_ticks, sig.tot_ns, rep.clamped_tdc_overflows);
            pla_words.push_back((1u << 26) | (target_ch << 19) | static_cast<std::uint32_t>(trail_ticks));
            ++rep.synthesized_trailing_words;
        }
    }

    // 2. FIELD_GV_NEW (fieldID = 26486, region 0x1, V1190 GEO = 0..7).
    auto& vdc_words_by_geo = sc.vdc_words_by_geo;
    for (auto& gw : vdc_words_by_geo) gw.clear();
    std::array<std::array<std::uint8_t, 128>, 8> vdc_multi{};

    for (const auto& sig : sigs) {
        if (sig.category != signal_cat::kVdc || sig.detector_id < 0 || sig.detector_id >= 800) continue;
        int plane = 0;
        if (sig.detector_id >= starts[3]) plane = 3;
        else if (sig.detector_id >= starts[2]) plane = 2;
        else if (sig.detector_id >= starts[1]) plane = 1;
        const int wire_0based = static_cast<int>(sig.detector_id) - starts[static_cast<std::size_t>(plane)];
        const auto [geo, ch] = wsana_gr_inverse_vdc(plane, wire_0based);
        if (geo < 0 || ch < 0) {
            ++rep.unmapped_vdc_wires;
            continue;
        }

        auto& mcnt = vdc_multi[static_cast<std::size_t>(geo)][static_cast<std::size_t>(ch)];
        if (mcnt >= kWsanaMaxMulti) continue;
        if (!std::isfinite(sig.time_ns)) continue;
        ++mcnt;

        const double dt_ns = sig.time_ns - pl_ref_ns;
        const long long lead_ticks =
            safe_lead_tick_from_rel_ns(dt_ns + calib.bld_vdc_offset_ns, rep.clamped_tdc_overflows);
        auto& gwords = vdc_words_by_geo[static_cast<std::size_t>(geo)];
        gwords.push_back((static_cast<std::uint32_t>(ch) << 19) | static_cast<std::uint32_t>(lead_ticks));
        ++rep.v1190_leading_words;

        if (opts.synthesize_trailing_from_tot) {
            const long long trail_ticks = safe_trail_tick(lead_ticks, sig.tot_ns, rep.clamped_tdc_overflows);
            gwords.push_back((1u << 26) | (static_cast<std::uint32_t>(ch) << 19) |
                             static_cast<std::uint32_t>(trail_ticks));
            ++rep.synthesized_trailing_words;
        }
    }

    Bld1Field fld_pla{};
    fld_pla.field_id = kWsanaFieldPla;
    {
        Bld1Region reg = acquire_region(sc);
        reg.region_id = 0x1u;
        if (reg.payload.capacity() < (pla_words.size() + 2) * 4) {
            reg.payload.reserve((pla_words.size() + 2) * 4);
        }
        append_v1190_word(reg.payload, (0x08u << 27) | kWsanaPlaGeo);
        for (std::uint32_t w : pla_words) append_v1190_word(reg.payload, w);
        append_v1190_word(reg.payload, (0x10u << 27) | kWsanaPlaGeo);
        fld_pla.regions.push_back(std::move(reg));
    }

    Bld1Field fld_gv{};
    fld_gv.field_id = kWsanaFieldGvNew;
    Bld1Region cur_gv_reg = acquire_region(sc);
    cur_gv_reg.region_id = 0x1u;

    for (std::uint8_t geo = 0; geo < 8; ++geo) {
        const auto& gwords = vdc_words_by_geo[geo];
        if (gwords.empty()) continue;
        const std::size_t mod_bytes = (4 + gwords.size()) * 4;
        if (!cur_gv_reg.payload.empty() && ((cur_gv_reg.payload.size() + mod_bytes) / 2) > 0x0fffu) {
            fld_gv.regions.push_back(std::move(cur_gv_reg));
            cur_gv_reg = acquire_region(sc);
            cur_gv_reg.region_id = 0x1u;
        }
        append_v1190_word(cur_gv_reg.payload, (0x08u << 27) | geo);
        append_v1190_word(cur_gv_reg.payload,
                          (kWsanaVdcRefCh1 << 19) | static_cast<std::uint32_t>(kWsanaRefTick));
        append_v1190_word(cur_gv_reg.payload,
                          (kWsanaVdcRefCh2 << 19) | static_cast<std::uint32_t>(kWsanaRefTick));
        rep.v1190_leading_words += 2;
        for (std::uint32_t w : gwords) append_v1190_word(cur_gv_reg.payload, w);
        append_v1190_word(cur_gv_reg.payload, (0x10u << 27) | geo);
    }
    if (!cur_gv_reg.payload.empty()) {
        fld_gv.regions.push_back(std::move(cur_gv_reg));
    } else if (sc.region_pool.size() < 64) {
        sc.region_pool.push_back(std::move(cur_gv_reg));
    }

    ev_bytes_out = 24 + fld_pla.regions[0].payload.size();
    for (const auto& r : fld_gv.regions) ev_bytes_out += 2 + r.payload.size();

    bev.fields.push_back(std::move(fld_pla));
    if (!fld_gv.regions.empty()) {
        bev.fields.push_back(std::move(fld_gv));
    }
}

inline void recycle_block_regions(Bld1Block& blk, Bld1EncodeScratch& sc) {
    for (auto& ev : blk.events) {
        for (auto& f : ev.fields) {
            for (auto& r : f.regions) {
                r.payload.clear();
                if (sc.region_pool.size() < 64) {
                    sc.region_pool.push_back(std::move(r));
                }
            }
            f.regions.clear();
        }
        ev.fields.clear();
    }
    blk.events.clear();
}

} // namespace detail::bld1_codec

GR_DETAIL_DEF std::pair<int, int> wsana_gr_inverse_vdc(int plane, int wire_0based) noexcept {
    static const detail::bld1_codec::InverseTable kInv{};
    if (plane < 0 || plane >= 4 || wire_0based < 0 || wire_0based >= 208) {
        return {-1, -1};
    }
    return kInv.table[static_cast<std::size_t>(plane)][static_cast<std::size_t>(wire_0based)];
}

GR_DETAIL_DEF Bld1StreamWriter::Bld1StreamWriter(const std::filesystem::path& output_bld_path,
                                                 const DetectorCalib& calib,
                                                 const BldExportOptions& opts,
                                                 std::uint64_t initial_run)
    : out_path_(output_bld_path), calib_(calib), opts_(opts) {
    if (!detail::calib::valid_vdc_offsets(calib_.plane_wire_starts)) {
        throw std::invalid_argument("BLD1 conversion requires valid plane_wire_starts (vdc_id_offsets)");
    }
    auto st = std::make_shared<AtomicOutputFile>(out_path_, opts_.allow_overwrite, opts_.source_input_path);
    st->open_ofstream(out_, io_buf_);
    staging_ = std::move(st);
    impl_ = std::make_shared<detail::bld1_codec::WriterImpl>();

    rep_.run_number = initial_run;
    pending_unixtime_ = opts_.run_unixtime;
    pending_comment_ = opts_.run_comment;
}

GR_DETAIL_DEF Bld1StreamWriter::~Bld1StreamWriter() {
    if (!finalized_) {
        if (out_.is_open()) {
            out_.close();
        }
        if (staging_) {
            static_cast<AtomicOutputFile*>(staging_.get())->abort();
        }
    }
}

GR_DETAIL_DEF void Bld1StreamWriter::set_run_metadata(std::uint64_t run,
                                                      std::uint64_t start_unixtime,
                                                      const std::string& run_comment) noexcept {
    if (run != 0 && rep_.run_number == 0) rep_.run_number = run;
    if (opts_.run_unixtime == 0 && start_unixtime != 0 && pending_unixtime_ == 0) {
        pending_unixtime_ = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(start_unixtime, 0xffffffffull));
    }
    if (opts_.run_comment.empty() && !run_comment.empty() && pending_comment_.empty()) {
        pending_comment_ = run_comment;
    }
}

GR_DETAIL_DEF void Bld1StreamWriter::write_batch(const EventBatch& batch) {
    detail::bld1_codec::require_bld(!finalized_, "cannot write to finalized Bld1StreamWriter");
    if (batch.num_events() == 0) return;

    auto& impl = *static_cast<detail::bld1_codec::WriterImpl*>(impl_.get());
    auto& sc = impl.scratch;

    std::uint64_t run = batch.provenance.run;
    if (run == 0 && !batch.run.empty()) run = batch.run.front();
    set_run_metadata(run, batch.provenance.start_unixtime, batch.provenance.run_comment);

    auto ensure_header = [&]() {
        if (run_header_written_) return;
        if (run != 0) rep_.run_number = run;
        const std::uint32_t eff_ts = (opts_.run_unixtime != 0) ? opts_.run_unixtime : pending_unixtime_;
        const std::string& eff_com = !opts_.run_comment.empty()
                                         ? opts_.run_comment
                                         : (!pending_comment_.empty()
                                                ? pending_comment_
                                                : std::string("GR NestDAQ->BLD1 Ver4.0 V1190"));
        rep_.run_unixtime = eff_ts;
        const auto rc = detail::bld1_codec::make_ver4_run_comment_block(
            bld_seq_++, rep_.run_number, eff_ts, eff_com);
        detail::bld1_codec::serialize_and_write_block(out_, rc, sc);
        run_header_written_ = true;
    };

    auto flush_block = [&]() {
        if (impl.cur_block.events.empty()) return;
        ensure_header();

        if (opts_.append_block_end_event) {
            detail::bld1_codec::Bld1Event end_ev{};
            end_ev.event_id = 1;
            end_ev.event_number = static_cast<std::uint16_t>(impl.cur_block.events.size());
            impl.cur_block.events.push_back(std::move(end_ev));
        }

        auto& env = impl.cur_block.envelope_header;
        env.fill(0);
        env[0] = 'B';
        env[1] = 'L';
        env[2] = 'D';
        env[3] = '1';
        const std::uint32_t seq = bld_seq_++;
        env[4] = static_cast<std::uint8_t>((seq >> 24) & 0xffu);
        env[5] = static_cast<std::uint8_t>((seq >> 16) & 0xffu);
        env[6] = static_cast<std::uint8_t>((seq >> 8) & 0xffu);
        env[7] = static_cast<std::uint8_t>(seq & 0xffu);
        env[15] = 32u;

        detail::bld1_codec::serialize_and_write_block(out_, impl.cur_block, sc);
        ++rep_.blocks_written;

        detail::bld1_codec::recycle_block_regions(impl.cur_block, sc);
        impl.cur_block.block_header.fill(0);
        impl.cur_block.is_data_block = true;
        impl.cur_block.block_id = 0x0000u;
        impl.cur_block.block_number = static_cast<std::uint16_t>(rep_.blocks_written + 1);
        impl.cur_block.has_trailer = true;
        impl.cur_block_est_bytes = 0;
    };

    ensure_header();

    for (std::size_t ev = 0; ev < batch.num_events(); ++ev) {
        std::size_t ev_bytes = 0;
        detail::bld1_codec::Bld1Event bev{};
        detail::bld1_codec::encode_one_calibrated_event_to_bld1(
            batch, ev, calib_, opts_, rep_, ev_bytes, sc, bev);
        if (!impl.cur_block.events.empty() &&
            (impl.cur_block.events.size() >= opts_.events_per_block ||
             impl.cur_block_est_bytes + ev_bytes > 110000u)) {
            flush_block();
        }
        bev.event_number = static_cast<std::uint16_t>(impl.cur_block.events.size());
        impl.cur_block.events.push_back(std::move(bev));
        impl.cur_block_est_bytes += ev_bytes;
        ++rep_.exported_events;
    }
}

GR_DETAIL_DEF BldConversionReport Bld1StreamWriter::finalize() {
    if (!finalized_) {
        auto& impl = *static_cast<detail::bld1_codec::WriterImpl*>(impl_.get());
        auto& sc = impl.scratch;

        if (!run_header_written_) {
            const std::uint32_t eff_ts = (opts_.run_unixtime != 0) ? opts_.run_unixtime : pending_unixtime_;
            const std::string& eff_com = !opts_.run_comment.empty()
                                             ? opts_.run_comment
                                             : (!pending_comment_.empty()
                                                    ? pending_comment_
                                                    : std::string("GR NestDAQ->BLD1 Ver4.0 V1190"));
            rep_.run_unixtime = eff_ts;
            const auto rc = detail::bld1_codec::make_ver4_run_comment_block(
                bld_seq_++, rep_.run_number, eff_ts, eff_com);
            detail::bld1_codec::serialize_and_write_block(out_, rc, sc);
            run_header_written_ = true;
        }

        if (!impl.cur_block.events.empty()) {
            if (opts_.append_block_end_event) {
                detail::bld1_codec::Bld1Event end_ev{};
                end_ev.event_id = 1;
                end_ev.event_number = static_cast<std::uint16_t>(impl.cur_block.events.size());
                impl.cur_block.events.push_back(std::move(end_ev));
            }
            auto& env = impl.cur_block.envelope_header;
            env.fill(0);
            env[0] = 'B';
            env[1] = 'L';
            env[2] = 'D';
            env[3] = '1';
            const std::uint32_t seq = bld_seq_++;
            env[4] = static_cast<std::uint8_t>((seq >> 24) & 0xffu);
            env[5] = static_cast<std::uint8_t>((seq >> 16) & 0xffu);
            env[6] = static_cast<std::uint8_t>((seq >> 8) & 0xffu);
            env[7] = static_cast<std::uint8_t>(seq & 0xffu);
            env[15] = 32u;

            detail::bld1_codec::serialize_and_write_block(out_, impl.cur_block, sc);
            ++rep_.blocks_written;
            detail::bld1_codec::recycle_block_regions(impl.cur_block, sc);
            impl.cur_block_est_bytes = 0;
        }

        detail::bld1_codec::require_bld(staging_ != nullptr, "internal error: missing BLD1 staging handle");
        static_cast<AtomicOutputFile*>(staging_.get())->commit_ofstream(out_);
        finalized_ = true;
    }
    return rep_;
}

GR_DETAIL_DEF BldConversionReport export_batch_to_bld1(const EventBatch& batch,
                                                       const DetectorCalib& calib,
                                                       const std::filesystem::path& output_bld_path,
                                                       const BldExportOptions& opts) {
    Bld1StreamWriter writer(output_bld_path, calib, opts, batch.provenance.run);
    writer.set_run_metadata(batch.provenance.run, batch.provenance.start_unixtime, batch.provenance.run_comment);
    writer.write_batch(batch);
    return writer.finalize();
}

} // namespace gr
