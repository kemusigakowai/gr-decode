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

inline void patch_be16(std::vector<std::uint8_t>& out, std::size_t pos, std::uint16_t value) noexcept {
    out[pos] = static_cast<std::uint8_t>((value >> 8) & 0xffu);
    out[pos + 1] = static_cast<std::uint8_t>(value & 0xffu);
}

struct PendingPlaHit {
    std::uint32_t ch{0};
    double time_ns{0.0};
    double tot_ns{0.0};
};

struct PendingVdcHit {
    std::uint32_t ch{0};
    double time_ns{0.0};
    double tot_ns{0.0};
};

struct Bld1EncodeScratch {
    std::vector<double> ref_left_times;
    std::vector<double> ref_right_times;
    std::vector<PendingPlaHit> pending_pla;
    std::array<std::vector<PendingVdcHit>, 8> pending_vdc_by_geo;
    std::vector<std::uint32_t> pla_words;
    std::array<std::vector<std::uint32_t>, 8> vdc_words_by_geo;
    std::vector<std::uint8_t> block_bytes;
};

struct WriterImpl {
    std::size_t cur_event_count{0};
    std::uint16_t cur_block_number{1};
    std::size_t cur_block_est_bytes{0};
    Bld1EncodeScratch scratch{};

    WriterImpl() {
        scratch.block_bytes.reserve(131072u);
    }
};

inline void write_envelope_and_block(std::ofstream& out,
                                     std::uint32_t seq_num,
                                     const std::vector<std::uint8_t>& block_bytes) {
    std::array<std::uint8_t, 32> env{};
    env[0] = 'B';
    env[1] = 'L';
    env[2] = 'D';
    env[3] = '1';
    env[4] = static_cast<std::uint8_t>((seq_num >> 24) & 0xffu);
    env[5] = static_cast<std::uint8_t>((seq_num >> 16) & 0xffu);
    env[6] = static_cast<std::uint8_t>((seq_num >> 8) & 0xffu);
    env[7] = static_cast<std::uint8_t>(seq_num & 0xffu);
    const auto bsize = static_cast<std::uint32_t>(block_bytes.size());
    env[8] = static_cast<std::uint8_t>((bsize >> 24) & 0xffu);
    env[9] = static_cast<std::uint8_t>((bsize >> 16) & 0xffu);
    env[10] = static_cast<std::uint8_t>((bsize >> 8) & 0xffu);
    env[11] = static_cast<std::uint8_t>(bsize & 0xffu);
    env[15] = 32u; // hsize = 32 bytes

    out.write(reinterpret_cast<const char*>(env.data()), static_cast<std::streamsize>(env.size()));
    out.write(reinterpret_cast<const char*>(block_bytes.data()),
              static_cast<std::streamsize>(block_bytes.size()));
    require_bld(bool(out), "I/O error writing BLD1 block");
}

inline void write_ver4_run_comment_block(std::ofstream& out,
                                         std::uint32_t seq_num,
                                         std::uint64_t run,
                                         std::uint32_t unixtime,
                                         const std::string& comment_ascii,
                                         Bld1EncodeScratch& sc) {
    auto& block_bytes = sc.block_bytes;
    block_bytes.clear();
    if (block_bytes.capacity() < 156u) block_bytes.reserve(156u);

    // Ver 4.0 BlkHeader (blockSize = 0xfff0, blockSize32_l = 70 halfwords, blockSize32_u = 0).
    append_be<std::uint16_t>(block_bytes, 0xffffu);
    append_be<std::uint16_t>(block_bytes, 8u);
    append_be<std::uint16_t>(block_bytes, 0x0f01u);
    append_be<std::uint16_t>(block_bytes, 0xfff0u);
    append_be<std::uint16_t>(block_bytes, 0u);
    append_be<std::uint16_t>(block_bytes, 0u);
    append_be<std::uint16_t>(block_bytes, 70u);
    append_be<std::uint16_t>(block_bytes, 0u);

    // 140-byte Ver 4.0 RunComment.
    append_be<std::uint16_t>(block_bytes, 0x0400u);     // ComVar4_0
    append_be<std::uint16_t>(block_bytes, 0u);          // res1
    append_be<std::uint32_t>(block_bytes, 0x01020304u); // byte order tag
    append_be<std::uint32_t>(block_bytes, unixtime);
    append_be<std::uint16_t>(block_bytes, static_cast<std::uint16_t>(run & 0xffffu));
    append_be<std::uint16_t>(block_bytes, 0u);          // res2
    // MaxComLen = 124 bytes; wsana::strncpy_uchida reads dst[i] = src[i*2 + 1].
    std::array<std::uint8_t, 124> com{};
    const std::size_t max_chars = std::min<std::size_t>(61, comment_ascii.size());
    for (std::size_t i = 0; i < max_chars; ++i) {
        com[i * 2 + 1] = static_cast<std::uint8_t>(comment_ascii[i]);
    }
    block_bytes.insert(block_bytes.end(), com.begin(), com.end());

    write_envelope_and_block(out, seq_num, block_bytes);
    block_bytes.clear();
}

inline void ensure_data_block_header(std::vector<std::uint8_t>& block_bytes) {
    if (!block_bytes.empty()) return;
    block_bytes.resize(16u, 0u);
}

inline void flush_data_block(std::ofstream& out,
                             std::uint32_t seq_num,
                             bool append_block_end_event,
                             WriterImpl& impl) {
    auto& block_bytes = impl.scratch.block_bytes;
    if (impl.cur_event_count == 0) return;

    if (append_block_end_event) {
        append_be<std::uint16_t>(block_bytes, 0xffdfu);
        append_be<std::uint16_t>(block_bytes, 6u);
        append_be<std::uint16_t>(block_bytes, 1u);
        append_be<std::uint16_t>(block_bytes, 0u);
        append_be<std::uint16_t>(block_bytes, static_cast<std::uint16_t>(impl.cur_event_count));
        append_be<std::uint16_t>(block_bytes, 0u);
        ++impl.cur_event_count;
    }

    // Block trailer
    append_be<std::uint16_t>(block_bytes, 0xffefu);
    append_be<std::uint16_t>(block_bytes, 2u);

    const std::size_t data_words = (block_bytes.size() - 16u) / 2u;
    require_bld(data_words <= 0xffffffffull, "MT block body exceeds 32-bit word limit");

    patch_be16(block_bytes, 0u, 0xffffu);
    patch_be16(block_bytes, 2u, 8u);
    patch_be16(block_bytes, 4u, 0x0000u);
    patch_be16(block_bytes, 6u, 0xfff0u);
    patch_be16(block_bytes, 8u, impl.cur_block_number);
    patch_be16(block_bytes, 10u, static_cast<std::uint16_t>(impl.cur_event_count));
    patch_be16(block_bytes, 12u, static_cast<std::uint16_t>(data_words & 0xffffu));
    patch_be16(block_bytes, 14u, static_cast<std::uint16_t>((data_words >> 16) & 0xffffu));

    write_envelope_and_block(out, seq_num, block_bytes);

    block_bytes.clear();
    impl.cur_event_count = 0;
    impl.cur_block_est_bytes = 0;
}

inline void prepare_one_calibrated_event_for_bld1(const EventBatch& batch,
                                                  std::size_t ev,
                                                  const DetectorCalib& calib,
                                                  const BldExportOptions& opts,
                                                  BldConversionReport& rep,
                                                  bool& found_pl_ref_out,
                                                  std::size_t& ev_bytes_out,
                                                  Bld1EncodeScratch& sc) {
    const auto& starts = calib.plane_wire_starts;
    ++rep.input_events;

    if (!calib.fem_channels.empty()) {
        std::uint32_t last_fem_id = 0;
        bool has_last_fem = false;
        const std::array<ChannelMapEntry, 256>* last_fem_row = nullptr;
        for (const auto& rh : batch.event_raw_hits(ev)) {
            if (rh.word_tag != 0x0b) continue;
            if (rh.channel >= 256u) {
                ++rep.unmapped_raw_hits;
                continue;
            }
            if (!has_last_fem || rh.fem_id != last_fem_id) {
                last_fem_id = rh.fem_id;
                has_last_fem = true;
                const int fslot = calib.lookup_exact_fem_slot(rh.fem_id);
                last_fem_row = (fslot >= 0 && static_cast<std::size_t>(fslot) < calib.fem_channels.size())
                                   ? &calib.fem_channels[static_cast<std::size_t>(fslot)]
                                   : nullptr;
            }
            if (!last_fem_row || (*last_fem_row)[rh.channel].group < 0) {
                ++rep.unmapped_raw_hits;
            }
        }
    }

    // Single pass over signals: collect ref candidates, PLA/RF candidates, and VDC candidates.
    const auto sigs = batch.event_signals(ev);
    sc.ref_left_times.clear();
    sc.ref_right_times.clear();
    sc.pending_pla.clear();
    for (auto& pv : sc.pending_vdc_by_geo) pv.clear();

    std::array<std::size_t, 16> pla_ch_multi{};
    std::array<std::array<std::uint8_t, 128>, 8> vdc_multi{};

    for (const auto& sig : sigs) {
        if (sig.category == signal_cat::kPlasticStraight) {
            if (std::isfinite(sig.time_ns)) {
                if (sig.detector_id == calib.pl_ref_left_id) sc.ref_left_times.push_back(sig.time_ns);
                if (sig.detector_id == calib.pl_ref_right_id) sc.ref_right_times.push_back(sig.time_ns);
            }
            if (sig.detector_id >= 0 && sig.detector_id < 6) {
                const auto target_ch = static_cast<std::uint32_t>(sig.detector_id);
                if (pla_ch_multi[target_ch] < kWsanaMaxMulti && std::isfinite(sig.time_ns)) {
                    ++pla_ch_multi[target_ch];
                    sc.pending_pla.push_back(PendingPlaHit{target_ch, sig.time_ns, sig.tot_ns});
                }
            }
        } else if (sig.category == signal_cat::kRf) {
            if (sig.detector_id >= 0 && sig.detector_id < 3) {
                const auto target_ch = 8u + static_cast<std::uint32_t>(sig.detector_id);
                if (target_ch < 15u && pla_ch_multi[target_ch] < kWsanaMaxMulti && std::isfinite(sig.time_ns)) {
                    ++pla_ch_multi[target_ch];
                    sc.pending_pla.push_back(PendingPlaHit{target_ch, sig.time_ns, sig.tot_ns});
                }
            }
        } else if (sig.category == signal_cat::kVdc) {
            if (sig.detector_id < 0 || sig.detector_id >= 800) continue;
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
            if (mcnt >= kWsanaMaxMulti || !std::isfinite(sig.time_ns)) continue;
            ++mcnt;
            sc.pending_vdc_by_geo[static_cast<std::size_t>(geo)].push_back(
                PendingVdcHit{static_cast<std::uint32_t>(ch), sig.time_ns, sig.tot_ns});
        }
    }

    // Determine event PL reference time (first PlasticStraight L/R coincidence).
    double pl_ref_ns = 0.0;
    bool found_pl_ref = false;
    for (double lt : sc.ref_left_times) {
        for (double rt : sc.ref_right_times) {
            if (std::abs(lt - rt) <= calib.pl_coincidence_ns) {
                pl_ref_ns = 0.5 * (lt + rt);
                found_pl_ref = true;
                break;
            }
        }
        if (found_pl_ref) break;
    }
    found_pl_ref_out = found_pl_ref;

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
        ev_bytes_out = 24u + (pla_words.size() + 2u) * 4u;
        return;
    }

    for (const auto& ph : sc.pending_pla) {
        const double rel_ns = ph.time_ns - pl_ref_ns;
        const long long lead_ticks = safe_lead_tick_from_rel_ns(rel_ns, rep.clamped_tdc_overflows);
        pla_words.push_back((ph.ch << 19) | static_cast<std::uint32_t>(lead_ticks));
        ++rep.v1190_leading_words;
        if (opts.synthesize_trailing_from_tot) {
            const long long trail_ticks = safe_trail_tick(lead_ticks, ph.tot_ns, rep.clamped_tdc_overflows);
            pla_words.push_back((1u << 26) | (ph.ch << 19) | static_cast<std::uint32_t>(trail_ticks));
            ++rep.synthesized_trailing_words;
        }
    }

    // 2. FIELD_GV_NEW (fieldID = 26486, region 0x1, V1190 GEO = 0..7).
    auto& vdc_words_by_geo = sc.vdc_words_by_geo;
    std::size_t gv_bytes = 0;
    std::size_t cur_reg_bytes = 0;
    for (std::size_t geo = 0; geo < 8; ++geo) {
        auto& gwords = vdc_words_by_geo[geo];
        gwords.clear();
        for (const auto& vh : sc.pending_vdc_by_geo[geo]) {
            const double dt_ns = vh.time_ns - pl_ref_ns;
            const long long lead_ticks =
                safe_lead_tick_from_rel_ns(dt_ns + calib.bld_vdc_offset_ns, rep.clamped_tdc_overflows);
            gwords.push_back((vh.ch << 19) | static_cast<std::uint32_t>(lead_ticks));
            ++rep.v1190_leading_words;
            if (opts.synthesize_trailing_from_tot) {
                const long long trail_ticks = safe_trail_tick(lead_ticks, vh.tot_ns, rep.clamped_tdc_overflows);
                gwords.push_back((1u << 26) | (vh.ch << 19) | static_cast<std::uint32_t>(trail_ticks));
                ++rep.synthesized_trailing_words;
            }
        }
        if (gwords.empty()) continue;
        const std::size_t mod_bytes = (4u + gwords.size()) * 4u;
        if (cur_reg_bytes > 0u && ((cur_reg_bytes + mod_bytes) / 2u) > 0x0fffu) {
            gv_bytes += 2u + cur_reg_bytes;
            cur_reg_bytes = 0u;
        }
        cur_reg_bytes += mod_bytes;
    }
    if (cur_reg_bytes > 0u) gv_bytes += 2u + cur_reg_bytes;

    ev_bytes_out = 24u + (pla_words.size() + 2u) * 4u + gv_bytes;
}

inline void append_prepared_event_to_block(std::vector<std::uint8_t>& block_bytes,
                                           std::uint16_t event_number,
                                           bool found_pl_ref,
                                           BldConversionReport& rep,
                                           const Bld1EncodeScratch& sc) {
    ensure_data_block_header(block_bytes);

    bool has_gv = false;
    if (found_pl_ref) {
        for (const auto& gwords : sc.vdc_words_by_geo) {
            if (!gwords.empty()) {
                has_gv = true;
                break;
            }
        }
    }
    const std::uint16_t nfields = has_gv ? 2u : 1u;

    // Event header (6 words = 12 bytes)
    append_be<std::uint16_t>(block_bytes, 0xffdfu);
    append_be<std::uint16_t>(block_bytes, 6u);
    append_be<std::uint16_t>(block_bytes, 0u); // event_id
    const std::size_t ev_words_pos = block_bytes.size();
    append_be<std::uint16_t>(block_bytes, 0u); // placeholder ev_body_words
    append_be<std::uint16_t>(block_bytes, event_number);
    append_be<std::uint16_t>(block_bytes, nfields);
    const std::size_t ev_body_start = block_bytes.size();

    // 1. FIELD_PLA
    {
        append_be<std::uint16_t>(block_bytes, 0xffcfu);
        append_be<std::uint16_t>(block_bytes, 4u);
        append_be<std::uint16_t>(block_bytes, kWsanaFieldPla);
        const std::size_t fld_words_pos = block_bytes.size();
        append_be<std::uint16_t>(block_bytes, 0u); // placeholder fld_body_words
        const std::size_t fld_body_start = block_bytes.size();

        const std::size_t pla_payload_bytes = (sc.pla_words.size() + 2u) * 4u;
        require_bld(pla_payload_bytes % 2 == 0 && (pla_payload_bytes / 2u) <= 0x0fffu,
                    "region payload must be 16-bit aligned and <= 4095 words");
        const auto desc = static_cast<std::uint16_t>((0x1u << 12) | (pla_payload_bytes / 2u));
        append_be<std::uint16_t>(block_bytes, desc);
        append_v1190_word(block_bytes, (0x08u << 27) | kWsanaPlaGeo);
        for (std::uint32_t w : sc.pla_words) append_v1190_word(block_bytes, w);
        append_v1190_word(block_bytes, (0x10u << 27) | kWsanaPlaGeo);

        const std::size_t fld_words = (block_bytes.size() - fld_body_start) / 2u;
        require_bld(fld_words <= 0xffffu, "BLD1 field exceeds 16-bit word limit");
        patch_be16(block_bytes, fld_words_pos, static_cast<std::uint16_t>(fld_words));
    }

    // 2. FIELD_GV_NEW
    if (has_gv) {
        append_be<std::uint16_t>(block_bytes, 0xffcfu);
        append_be<std::uint16_t>(block_bytes, 4u);
        append_be<std::uint16_t>(block_bytes, kWsanaFieldGvNew);
        const std::size_t fld_words_pos = block_bytes.size();
        append_be<std::uint16_t>(block_bytes, 0u); // placeholder fld_body_words
        const std::size_t fld_body_start = block_bytes.size();

        std::size_t reg_desc_pos = block_bytes.size();
        std::size_t reg_payload_start = 0;
        bool reg_open = false;

        auto close_reg = [&]() {
            if (!reg_open) return;
            const std::size_t rbytes = block_bytes.size() - reg_payload_start;
            require_bld(rbytes % 2 == 0 && (rbytes / 2u) <= 0x0fffu,
                        "region payload must be 16-bit aligned and <= 4095 words");
            patch_be16(block_bytes, reg_desc_pos,
                       static_cast<std::uint16_t>((0x1u << 12) | (rbytes / 2u)));
            reg_open = false;
        };

        for (std::uint8_t geo = 0; geo < 8; ++geo) {
            const auto& gwords = sc.vdc_words_by_geo[geo];
            if (gwords.empty()) continue;
            const std::size_t mod_bytes = (4u + gwords.size()) * 4u;
            if (reg_open && (((block_bytes.size() - reg_payload_start) + mod_bytes) / 2u) > 0x0fffu) {
                close_reg();
            }
            if (!reg_open) {
                reg_desc_pos = block_bytes.size();
                append_be<std::uint16_t>(block_bytes, 0u); // placeholder region desc
                reg_payload_start = block_bytes.size();
                reg_open = true;
            }
            append_v1190_word(block_bytes, (0x08u << 27) | geo);
            append_v1190_word(block_bytes,
                              (kWsanaVdcRefCh1 << 19) | static_cast<std::uint32_t>(kWsanaRefTick));
            append_v1190_word(block_bytes,
                              (kWsanaVdcRefCh2 << 19) | static_cast<std::uint32_t>(kWsanaRefTick));
            rep.v1190_leading_words += 2;
            for (std::uint32_t w : gwords) append_v1190_word(block_bytes, w);
            append_v1190_word(block_bytes, (0x10u << 27) | geo);
        }
        close_reg();

        const std::size_t fld_words = (block_bytes.size() - fld_body_start) / 2u;
        require_bld(fld_words <= 0xffffu, "BLD1 field exceeds 16-bit word limit");
        patch_be16(block_bytes, fld_words_pos, static_cast<std::uint16_t>(fld_words));
    }

    const std::size_t ev_words = (block_bytes.size() - ev_body_start) / 2u;
    require_bld(ev_words <= 0xffffu, "BLD1 event exceeds 16-bit word limit");
    patch_be16(block_bytes, ev_words_pos, static_cast<std::uint16_t>(ev_words));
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
        detail::bld1_codec::write_ver4_run_comment_block(
            out_, bld_seq_++, rep_.run_number, eff_ts, eff_com, sc);
        run_header_written_ = true;
    };

    auto flush_block = [&]() {
        if (impl.cur_event_count == 0) return;
        ensure_header();
        detail::bld1_codec::flush_data_block(out_, bld_seq_++, opts_.append_block_end_event, impl);
        ++rep_.blocks_written;
        impl.cur_block_number = static_cast<std::uint16_t>(rep_.blocks_written + 1);
    };

    ensure_header();

    for (std::size_t ev = 0; ev < batch.num_events(); ++ev) {
        bool found_pl_ref = false;
        std::size_t ev_bytes = 0;
        detail::bld1_codec::prepare_one_calibrated_event_for_bld1(
            batch, ev, calib_, opts_, rep_, found_pl_ref, ev_bytes, sc);
        if (impl.cur_event_count > 0 &&
            (impl.cur_event_count >= opts_.events_per_block ||
             impl.cur_block_est_bytes + ev_bytes > 110000u)) {
            flush_block();
        }
        detail::bld1_codec::append_prepared_event_to_block(
            sc.block_bytes, static_cast<std::uint16_t>(impl.cur_event_count), found_pl_ref, rep_, sc);
        ++impl.cur_event_count;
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
            detail::bld1_codec::write_ver4_run_comment_block(
                out_, bld_seq_++, rep_.run_number, eff_ts, eff_com, sc);
            run_header_written_ = true;
        }

        if (impl.cur_event_count > 0) {
            detail::bld1_codec::flush_data_block(out_, bld_seq_++, opts_.append_block_end_event, impl);
            ++rep_.blocks_written;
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
