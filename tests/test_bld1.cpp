#include "gr/bld1.hpp"
#include "gr/endian.hpp"
#include "gr/pipeline.hpp"
#include "gr/storage.hpp"
#include "synth_nestdaq.hpp"

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

void check(bool ok, const std::string& msg) {
    if (!ok) throw std::runtime_error("test_bld1 failure: " + msg);
}

struct TempDir {
    fs::path path;
    explicit TempDir(const std::string& name) : path(fs::temp_directory_path() / name) {
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

struct DecodedV1190Word {
    std::uint16_t field_id{0};
    std::uint8_t geo{0};
    bool is_trailing{false};
    std::uint32_t ch{0};
    std::uint32_t tdc{0};
};

struct DecodedBldEvent {
    std::vector<std::uint16_t> field_ids;
    std::vector<DecodedV1190Word> words;
};

std::vector<std::uint8_t> slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary | std::ios::ate);
    check(bool(in), "cannot open " + p.string());
    const auto sz = static_cast<std::size_t>(in.tellg());
    in.seekg(0);
    std::vector<std::uint8_t> buf(sz);
    if (sz > 0) in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(sz));
    return buf;
}

std::vector<DecodedBldEvent> parse_bld1_events(const fs::path& p) {
    const auto raw = slurp(p);
    std::vector<DecodedBldEvent> out;
    std::size_t pos = 0;
    while (pos < raw.size()) {
        check(pos + 32 <= raw.size(), "envelope header truncated");
        check(raw[pos] == 'B' && raw[pos + 1] == 'L' && raw[pos + 2] == 'D' && raw[pos + 3] == '1',
              "BLD1 envelope magic");
        const std::uint32_t payload_bytes = gr::read_be<std::uint32_t>(raw, pos + 8);
        pos += 32;
        check(pos + payload_bytes <= raw.size(), "BLD1 block payload truncated");
        const std::size_t blk_end = pos + payload_bytes;

        check(pos + 16 <= blk_end, "BlkHeader truncated");
        const std::uint16_t blk_id = gr::read_be<std::uint16_t>(raw, pos + 4);
        const std::uint16_t blk_size_flag = gr::read_be<std::uint16_t>(raw, pos + 6);
        const std::uint32_t blk_size32 =
            (static_cast<std::uint32_t>(gr::read_be<std::uint16_t>(raw, pos + 14)) << 16) |
            gr::read_be<std::uint16_t>(raw, pos + 12);
        const std::size_t body_bytes =
            (blk_size_flag == 0xfff0u) ? (static_cast<std::size_t>(blk_size32) * 2u)
                                       : (static_cast<std::size_t>(blk_size_flag) * 2u);
        pos += 16;
        const bool is_data = (blk_id != 0x0f01u && blk_id != 0x0f02u && blk_id != 0x0f03u);
        if (!is_data) {
            pos = blk_end;
            continue;
        }
        const std::size_t data_end = std::min(pos + body_bytes, blk_end);
        while (pos < data_end) {
            if (pos + 2 > data_end) break;
            const std::uint16_t ev_tag = gr::read_be<std::uint16_t>(raw, pos);
            if (ev_tag == 0xffefu || ev_tag == 0xffffu) break;
            check(pos + 12 <= data_end, "EvtHeader truncated");
            const std::uint16_t ev_hdr_hw = gr::read_be<std::uint16_t>(raw, pos + 2);
            const std::uint16_t ev_sz_hw = gr::read_be<std::uint16_t>(raw, pos + 6);
            const std::uint16_t num_fields = gr::read_be<std::uint16_t>(raw, pos + 10);
            const std::size_t ev_end = pos + static_cast<std::size_t>(ev_hdr_hw + ev_sz_hw) * 2u;
            pos += static_cast<std::size_t>(ev_hdr_hw) * 2u;
            check(ev_end <= data_end, "event exceeds data block");

            DecodedBldEvent ev{};
            for (std::uint16_t fi = 0; fi < num_fields && pos < ev_end; ++fi) {
                check(pos + 8 <= ev_end, "FldHeader truncated");
                const std::uint16_t fld_hdr_hw = gr::read_be<std::uint16_t>(raw, pos + 2);
                const std::uint16_t fld_id = gr::read_be<std::uint16_t>(raw, pos + 4);
                const std::uint16_t fld_sz_hw = gr::read_be<std::uint16_t>(raw, pos + 6);
                const std::size_t fld_end = pos + static_cast<std::size_t>(fld_hdr_hw + fld_sz_hw) * 2u;
                pos += static_cast<std::size_t>(fld_hdr_hw) * 2u;
                check(fld_end <= ev_end, "field exceeds event");
                ev.field_ids.push_back(fld_id);

                while (pos < fld_end) {
                    check(pos + 2 <= fld_end, "RegHeader truncated");
                    const std::uint16_t reg_desc = gr::read_be<std::uint16_t>(raw, pos);
                    const std::uint8_t reg_id = static_cast<std::uint8_t>((reg_desc >> 12) & 0xfu);
                    const std::uint16_t reg_sz_hw = static_cast<std::uint16_t>(reg_desc & 0x0fffu);
                    const std::size_t reg_end = pos + 2 + static_cast<std::size_t>(reg_sz_hw) * 2u;
                    pos += 2;
                    if (reg_id == 0x1u) {
                        std::uint8_t cur_geo = 0;
                        while (pos + 4 <= reg_end) {
                            const std::uint16_t lo = gr::read_be<std::uint16_t>(raw, pos);
                            const std::uint16_t hi = gr::read_be<std::uint16_t>(raw, pos + 2);
                            pos += 4;
                            const std::uint32_t w = (static_cast<std::uint32_t>(hi) << 16) | lo;
                            const std::uint32_t wtype = (w >> 27) & 0x1fu;
                            if (wtype == 0x08u) {
                                cur_geo = static_cast<std::uint8_t>(w & 0x1fu);
                            } else if (wtype == 0x10u) {
                                // trailer
                            } else if (wtype == 0x00u) {
                                DecodedV1190Word dw{};
                                dw.field_id = fld_id;
                                dw.geo = cur_geo;
                                dw.is_trailing = ((w >> 26) & 1u) != 0;
                                dw.ch = (w >> 19) & 0x7fu;
                                dw.tdc = w & 0x7ffffu;
                                ev.words.push_back(dw);
                            }
                        }
                    }
                    pos = reg_end;
                }
                pos = fld_end;
            }
            pos = ev_end;
            out.push_back(std::move(ev));
        }
        pos = blk_end;
    }
    return out;
}

gr::BldConversionReport convert_to_bld(const fs::path& in_path,
                                       const fs::path& out_bld,
                                       const gr::CalibConfig& cfg) {
    gr::PipelineOptions popts = cfg.pipeline_opts;
    popts.allow_run_mismatch = true;
    popts.enable_drift_calibration = false;
    popts.enable_clustering = false;
    popts.enable_tracking = false;
    popts.enable_spectrum = false;
    popts.prune = {};

    gr::BldExportOptions bopts{};
    bopts.allow_overwrite = true;
    bopts.source_input_path = in_path;
    bopts.run_unixtime = 1700000000u; // fixed timestamp for deterministic SHA-256 comparison
    gr::Bld1StreamWriter writer(out_bld, cfg.calib, bopts);

    const auto sres = gr::run_streaming_pipeline(
        in_path, cfg.calib, gr::EventBuilderOptions{}, popts, 2048,
        [&](const gr::EventBatch& mb) { writer.write_batch(mb); },
        false);
    writer.set_run_metadata(sres.provenance.run, sres.provenance.start_unixtime, sres.provenance.run_comment);
    return writer.finalize();
}

void test_route_independence_offset_and_missing_ref() {
    TempDir td("gr_decode_test_bld1");
    gr::synth::SynthCalibOptions copts{};
    copts.bld_vdc_offset_ns = 0.0;
    const auto cp0 = gr::synth::create_synth_calib_dir(td.path / "calib0", copts);
    const auto cfg0 = gr::load_calib(cp0.dir);

    copts.bld_vdc_offset_ns = -125.0;
    const auto cp1 = gr::synth::create_synth_calib_dir(td.path / "calib1", copts);
    const auto cfg1 = gr::load_calib(cp1.dir);

    gr::synth::SynthRunSpec spec{};
    spec.run = 9400;
    // Event 0: normal physics event with valid pl_ref + VDC hits
    gr::synth::SynthPhysicsEvent e0{};
    e0.hbf_id = 10;
    e0.x_fp_mm = 0.0;
    e0.y_fp_mm = 0.0;
    e0.rf_offsets_ns = {10.0};
    spec.events.push_back(e0);
    // Event 1: missing reference (!found_pl_ref) -> must emit ONLY FIELD_PLA ref words (ch 15, ch 31)
    gr::synth::SynthPhysicsEvent e1 = e0;
    e1.hbf_id = 11;
    e1.emit_pl_ref = false;
    spec.events.push_back(e1);
    // Event 2: another normal physics event
    gr::synth::SynthPhysicsEvent e2 = e0;
    e2.hbf_id = 12;
    e2.x_fp_mm = 30.0;
    spec.events.push_back(e2);

    const fs::path dat = td.path / "run9400.dat";
    const fs::path grd = td.path / "run9400.grd";
    const fs::path bld_dat = td.path / "from_dat.bld";
    const fs::path bld_grd = td.path / "from_grd.bld";
    const fs::path bld_off = td.path / "with_offset.bld";

    gr::synth::write_file_bytes(dat, gr::synth::build_synth_physics_dat(spec, cfg0.calib));
    gr::write_grd_from_nestdaq(dat, grd);

    const auto r_dat = convert_to_bld(dat, bld_dat, cfg0);
    const auto r_grd = convert_to_bld(grd, bld_grd, cfg0);
    check(r_dat.exported_events == 3 && r_grd.exported_events == 3, "3 events exported");
    check(r_dat.missing_reference_events == 1 && r_grd.missing_reference_events == 1,
          "1 missing-ref event counted");
    check(gr::synth::file_sha256_hex(bld_dat) == gr::synth::file_sha256_hex(bld_grd),
          ".dat -> .bld and .dat -> .grd -> .bld SHA-256 identical");

    // Verify bld_vdc_offset_ns = -125.0 shifts every VDC hit by -1250 ticks (100 ps/tick)
    const auto r_off = convert_to_bld(grd, bld_off, cfg1);
    check(r_off.exported_events == 3 && r_off.clamped_tdc_overflows == 0,
          "offset export clean with 0 clamped overflows");
    check(r_dat.clamped_tdc_overflows == 0,
          "missing-ref export has 0 clamped overflows");

    const auto evs0 = parse_bld1_events(bld_dat);
    const auto evs1 = parse_bld1_events(bld_off);
    check(evs0.size() == 3 && evs1.size() == 3, "3 events parsed back from BLD1");

    // Event 1 (!found_pl_ref): ONLY FIELD_PLA (28780) with ch 15 & ch 31 == kWsanaRefTick
    check(evs0[1].field_ids.size() == 1 && evs0[1].field_ids[0] == 28780u,
          "!found_pl_ref emits only FIELD_PLA");
    check(evs0[1].words.size() == 2,
          "!found_pl_ref emits exactly 2 reference words (ch 15, ch 31)");
    for (const auto& w : evs0[1].words) {
        check((w.ch == 15u || w.ch == 31u) && w.tdc == static_cast<std::uint32_t>(gr::kWsanaRefTick),
              "!found_pl_ref ref word == kWsanaRefTick");
    }

    // Compare Event 0 VDC hit words (field_id == 26486, ch < 112)
    std::size_t compared_vdc = 0;
    for (std::size_t i = 0; i < evs0[0].words.size() && i < evs1[0].words.size(); ++i) {
        const auto& a = evs0[0].words[i];
        const auto& b = evs1[0].words[i];
        if (a.field_id == 26486u && !a.is_trailing && a.ch < 112u) {
            const long long diff = static_cast<long long>(b.tdc) - static_cast<long long>(a.tdc);
            check(diff == -1250ll, "bld_vdc_offset_ns = -125.0 shifts VDC tick by -1250");
            ++compared_vdc;
        }
    }
    check(compared_vdc > 0, "compared at least one VDC hit with offset");
}

void test_m2_extreme_offsets_tot_and_nan() {
    TempDir td("gr_decode_test_bld1_m2");
    gr::DetectorCalib calib{};
    const auto invalid_path = td.path / "missing_offsets.bld";
    bool rejected = false;
    try {
        gr::Bld1StreamWriter writer(invalid_path, calib, gr::BldExportOptions{});
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    check(rejected && !fs::exists(invalid_path), "reject missing VDC offsets before BLD1 output");
    calib.pl_ref_left_id = 0;
    calib.pl_ref_right_id = 1;
    calib.pl_coincidence_ns = 20.0;
    calib.plane_wire_starts = {0, 192, 400, 592};

    gr::EventBatch batch{};
    batch.provenance.run = 9401;
    batch.event_index.push_back(0);
    batch.hbf_id.push_back(1);
    batch.trigger_time_4ns.push_back(0);
    batch.has_trigger.push_back(1);
    batch.run.push_back(9401);
    batch.status_flags.push_back(0);
    batch.reference_count.push_back(1);
    batch.trigger_window_flags.push_back(0);
    batch.raw_hit_offsets.assign(2, 0);
    batch.signal_offsets.assign(1, 0);
    // Valid PL reference pair at t = 100.0 ns
    batch.signals.push_back(gr::CalibratedSignal{gr::signal_cat::kPlasticStraight, 0, 100.0, 20.0, 0});
    batch.signals.push_back(gr::CalibratedSignal{gr::signal_cat::kPlasticStraight, 1, 100.0, 20.0, 0});
    // Normal VDC hit with huge tot_ns = 1e30
    batch.signals.push_back(gr::CalibratedSignal{gr::signal_cat::kVdc, 0, 110.0, 1e30, 0});
    // VDC hit with NaN time_ns -> must be skipped safely
    batch.signals.push_back(gr::CalibratedSignal{
        gr::signal_cat::kVdc, 1, std::numeric_limits<double>::quiet_NaN(), 25.0, 0});
    // PLA hit with NaN time_ns -> must be skipped safely
    batch.signals.push_back(gr::CalibratedSignal{
        gr::signal_cat::kPlasticStraight, 2, std::numeric_limits<double>::quiet_NaN(), 25.0, 0});
    batch.signal_offsets.push_back(batch.signals.size());

    gr::BldExportOptions bopts{};
    bopts.allow_overwrite = true;
    bopts.synthesize_trailing_from_tot = true;
    bopts.run_unixtime = 1700000000u;

    // Case 1: bld_vdc_offset_ns = +1e30
    {
        auto c_hi = calib;
        c_hi.bld_vdc_offset_ns = 1e30;
        const fs::path out_hi = td.path / "hi.bld";
        const auto rep = gr::export_batch_to_bld1(batch, c_hi, out_hi, bopts);
        check(rep.exported_events == 1, "M2 +1e30: exported 1 event");
        check(rep.clamped_tdc_overflows >= 2, "M2 +1e30: counted lead and trail clamps");
        const auto evs = parse_bld1_events(out_hi);
        check(evs.size() == 1, "M2 +1e30: parsed 1 event");
        std::size_t vdc_lead = 0, vdc_trail = 0;
        for (const auto& w : evs[0].words) {
            if (w.field_id == 26486u && w.ch < 112u) {
                check(w.tdc == 524287u, "M2 +1e30: VDC ticks saturated to 524287");
                if (w.is_trailing) ++vdc_trail;
                else ++vdc_lead;
            }
            if (w.field_id == 28780u) {
                check(w.ch != 2u, "M2 +1e30: NaN PLA hit skipped");
            }
        }
        check(vdc_lead == 1 && vdc_trail == 1, "M2 +1e30: NaN VDC hit skipped, 1 valid pair emitted");
    }

    // Case 2: bld_vdc_offset_ns = -1e30 (with huge tot_ns = 1e30)
    {
        auto c_lo = calib;
        c_lo.bld_vdc_offset_ns = -1e30;
        const fs::path out_lo = td.path / "lo.bld";
        const auto rep = gr::export_batch_to_bld1(batch, c_lo, out_lo, bopts);
        check(rep.exported_events == 1, "M2 -1e30: exported 1 event");
        check(rep.clamped_tdc_overflows >= 2, "M2 -1e30: counted lead and tot clamps");
        const auto evs = parse_bld1_events(out_lo);
        check(evs.size() == 1, "M2 -1e30: parsed 1 event");
        std::size_t vdc_lead = 0, vdc_trail = 0;
        for (const auto& w : evs[0].words) {
            if (w.field_id == 26486u && w.ch < 112u) {
                if (w.is_trailing) {
                    check(w.tdc == 524287u, "M2 -1e30: huge tot trail saturated to 524287");
                    ++vdc_trail;
                } else {
                    check(w.tdc == 0u, "M2 -1e30: VDC lead saturated to 0");
                    ++vdc_lead;
                }
            }
        }
        check(vdc_lead == 1 && vdc_trail == 1, "M2 -1e30: NaN VDC hit skipped, 1 valid pair emitted");
    }
}

} // namespace

int main() {
    test_route_independence_offset_and_missing_ref();
    test_m2_extreme_offsets_tot_and_nan();
    std::cout << "test_bld1 OK\n";
    return 0;
}
