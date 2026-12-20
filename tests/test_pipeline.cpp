#include "gr/pipeline.hpp"
#include "gr/api.hpp"
#include "synth_nestdaq.hpp"

#include <cmath>
#include <filesystem>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

void check(bool ok, const std::string& msg) {
    if (!ok) throw std::runtime_error("test_pipeline failure: " + msg);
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

void test_select_best_track() {
    std::vector<gr::Track> tracks;
    check(gr::select_best_track(tracks) == nullptr, "empty tracks -> nullptr");

    gr::Track bad{};
    bad.track_id = -1;
    bad.ssr = 0.01;
    tracks.push_back(bad);
    check(gr::select_best_track(tracks) == nullptr, "only track_id != 1 -> nullptr");

    gr::Track g1{};
    g1.track_id = 1;
    g1.ssr = 2.5;
    g1.x_mm = 10.0;
    gr::Track g2{};
    g2.track_id = 1;
    g2.ssr = 0.5;
    g2.x_mm = 20.0;
    gr::Track g3{};
    g3.track_id = 1;
    g3.ssr = 0.5; // tie -> first wins (g2)
    g3.x_mm = 30.0;
    tracks.push_back(g1);
    tracks.push_back(g2);
    tracks.push_back(g3);

    const gr::Track* best = gr::select_best_track(tracks);
    check(best != nullptr && best->x_mm == 20.0, "select_best_track picks min ssr, first on tie");
}

void test_clusterize_translation_invariance() {
    gr::PipelineOptions opts{};
    opts.cluster_min_hits = 2;
    opts.cluster_max_hits = 6;
    opts.cluster_min_wires = 3;
    opts.cluster_time_window_ns = 200.0;

    auto run_shift = [&](std::int16_t wire_shift) {
        std::vector<gr::PlaneHit> hits;
        const double drifts[4] = {7.0, 2.0, 3.0, 8.0}; // slope = 5 mm/wire, pos_wire = base + 1.4
        for (int i = 0; i < 4; ++i) {
            gr::PlaneHit h{};
            h.plane = 0;
            h.wire = static_cast<std::int16_t>(wire_shift + i);
            h.dt_ns = -100.0;
            h.drift_mm = drifts[i];
            h.reference_ns = 2000.0;
            h.event_hit_index = static_cast<std::uint32_t>(i);
            hits.push_back(h);
        }
        std::vector<gr::Cluster> clusters;
        std::vector<gr::ClusterMember> members;
        gr::clusterize_plane(0, hits, opts, clusters, members, 0);
        check(clusters.size() == 1, "one cluster produced");
        return clusters[0];
    };

    const auto c0 = run_shift(10);
    const auto c1 = run_shift(150);
    check(std::abs((c1.pos_wire - 150.0) - (c0.pos_wire - 10.0)) < 1e-12,
          "centered least-squares cluster pos_wire is translation invariant");
    check(std::abs(c1.angle - c0.angle) < 1e-12,
          "centered least-squares cluster angle is translation invariant");
}

void test_full_pipeline_plastic_rf_kinematics_and_pileup() {
    TempDir td("gr_decode_test_pipeline");
    gr::synth::SynthCalibOptions copts{};
    copts.focal_dispersion_mm_per_pct = -218.51; // signed dispersion test
    copts.central_momentum_mev_c = 1000.0;
    copts.particle_mass_mev = 938.272;
    copts.rf_enabled = true;
    const auto cp = gr::synth::create_synth_calib_dir(td.path / "calib", copts);
    const auto cfg = gr::load_calib(cp.dir);

    gr::synth::SynthRunSpec spec{};
    spec.run = 9300;
    // Event 0: clean single-ref track at x=25.0, y=5.0, thx=2.0 deg, thy=-1.0 deg, single RF at +15 ns
    gr::synth::SynthPhysicsEvent e0{};
    e0.hbf_id = 1;
    e0.x_fp_mm = 25.0;
    e0.y_fp_mm = 5.0;
    e0.thx_deg = 2.0;
    e0.thy_deg = -1.0;
    e0.ps_tdiff_ns = 4.0;
    e0.ps_tot_l_ns = 36.0;
    e0.ps_tot_r_ns = 64.0;
    e0.rf_offsets_ns = {-80.0, 15.0, 120.0}; // free-running RF: closest to t_ref is +15.0
    spec.events.push_back(e0);

    // Event 1: pileup (reference_count == 2) -> rf_time_ns must be NaN
    gr::synth::SynthPhysicsEvent e1 = e0;
    e1.hbf_id = 2;
    e1.emit_double_pl_ref = true;
    e1.rf_offsets_ns = {10.0};
    spec.events.push_back(e1);

    // Event 2: no pl_ref -> no track, no reference
    gr::synth::SynthPhysicsEvent e2 = e0;
    e2.hbf_id = 3;
    e2.emit_pl_ref = false;
    e2.rf_offsets_ns = {10.0};
    spec.events.push_back(e2);

    const fs::path dat = td.path / "run9300.dat";
    gr::synth::write_file_bytes(dat, gr::synth::build_synth_physics_dat(spec, cfg.calib));

    std::size_t idx = 0;
    gr::for_each_event(dat, cfg, [&](gr::EventView ev) {
        const auto ps = ev.plastic_summary();
        if (idx == 0) {
            check(ev.reference_count() == 1, "event 0 unique ref");
            const gr::Track* tr = ev.best_track();
            check(tr != nullptr, "event 0 has good_fit track");
            check(std::abs(tr->x_mm - 25.0) < 0.1, "track x_mm recovered");
            check(std::abs(tr->y_mm - 5.0) < 0.1, "track y_mm recovered");
            check(std::abs(tr->thx_deg() - 2.0) < 0.05, "track thx_deg recovered");
            check(std::abs(tr->thy_deg() - (-1.0)) < 0.05, "track thy_deg recovered");
            check(tr->ssr >= 0.0 && tr->ssr < 0.05, "unclamped ssr near 0");

            // Kinematics with signed focal_dispersion_mm_per_pct = -218.51
            const double exp_delta = tr->x_mm / (-218.51);
            const double exp_p = 1000.0 * (1.0 + exp_delta / 100.0);
            const double exp_e = std::hypot(exp_p, 938.272) - 938.272;
            check(std::abs(tr->delta_percent - exp_delta) < 1e-12, "signed grp_rela");
            check(std::abs(tr->momentum_mev_c - exp_p) < 1e-9, "grp momentum");
            check(std::abs(tr->kinetic_energy_mev - exp_e) < 1e-9, "gre kinetic energy");

            // 0-based cluster_pos_wire stored directly on Track
            for (int p = 0; p < 4; ++p) {
                check(std::isfinite(tr->cluster_pos_wire[static_cast<std::size_t>(p)]),
                      "cluster_pos_wire populated");
                check(tr->cluster_pos_wire[static_cast<std::size_t>(p)] >= 0.0,
                      "cluster_pos_wire 0-based non-negative");
            }

            // Plastic summary for PS1..PS3 straight & attenuated
            for (int i = 0; i < 3; ++i) {
                check(ps.npair[static_cast<std::size_t>(i)] == 1, "pla straight npair==1");
                check(std::abs(ps.tot_geo_ns[static_cast<std::size_t>(i)] - 48.0) < 1e-3,
                      "pla straight sqrt(36*64)==48");
                check(std::abs(ps.tdiff_ns[static_cast<std::size_t>(i)] - 4.0) < 1e-3,
                      "pla straight tdiff==4.0");
                check(ps.att_npair[static_cast<std::size_t>(i)] == 1, "pla att npair==1");
                check(std::abs(ps.att_tot_geo_ns[static_cast<std::size_t>(i)] - std::sqrt(36.5 * 64.5)) < 1e-3,
                      "pla att sqrt(36.5*64.5) with LR +0.5 bin center");
            }

            // Free-running RF closest to t_ref is +15.0 ns
            check(ps.rf_nhit == 3, "rf_nhit == 3");
            check(std::abs(ps.rf_time_ns - 15.0) < 1e-3, "rf_time_ns selects closest hit (+15 ns)");
        } else if (idx == 1) {
            check(ev.reference_count() >= 2, "event 1 pileup reference_count >= 2");
            check(std::isnan(ps.rf_time_ns), "rf_time_ns is NaN on multi-ref pileup");
            check(ps.npair[1] == 2 && std::isnan(ps.tot_geo_ns[1]) && std::isnan(ps.tdiff_ns[1]),
                  "npair==2 sets tot_geo/tdiff to NaN");
        } else if (idx == 2) {
            check(ev.reference_count() == 0, "event 2 missing ref");
            check(ev.best_track() == nullptr, "event 2 no track");
            check(std::isnan(ps.rf_time_ns), "rf_time_ns is NaN with no reference");
        }
        ++idx;
    });
    check(idx == 3, "3 events processed");

    // Verify unclamped ssr in build_focal_track when clusters are deliberately mismatched
    gr::Cluster c0{0, 10.0, 0.0, 2000.0, 0, 0};
    gr::Cluster c1{1, 100.0, 0.0, 2000.0, 0, 0};
    gr::Cluster c2{2, 190.0, 0.0, 2000.0, 0, 0};
    gr::Cluster c3{3, 10.0, 0.0, 2000.0, 0, 0};
    const std::array<const gr::Cluster*, 4> cs{{&c0, &c1, &c2, &c3}};
    // With 4 planes, exact 4x4 solve has ~0 ssr; test momentum NaN when central_momentum_mev_c == 0
    auto zero_p_calib = cfg.calib;
    zero_p_calib.kinematics.central_momentum_mev_c = 0.0;
    const gr::Track t0 = gr::build_focal_track(cs, {0, 1, 2, 3}, {0, 1, 2, 3}, zero_p_calib, cfg.pipeline_opts);
    check(std::isfinite(t0.delta_percent), "delta_percent computed even when p0==0");
    check(std::isnan(t0.momentum_mev_c) && std::isnan(t0.kinetic_energy_mev),
          "momentum/ke are NaN when central_momentum_mev_c == 0");
}

void test_c2_invalid_geometry_rejected() {
    gr::DetectorCalib bad_calib{};
    check(!bad_calib.geometry.valid, "default DetectorCalib has geometry.valid == false");

    gr::PipelineOptions track_opts{};
    track_opts.enable_tracking = true;
    bool threw_session = false;
    try {
        gr::GrPipelineSession s(bad_calib, track_opts);
        (void)s;
    } catch (const std::invalid_argument&) {
        threw_session = true;
    }
    check(threw_session, "C2: GrPipelineSession throws invalid_argument when tracking && !geometry.valid");

    gr::PipelineOptions raw_opts{};
    raw_opts.enable_mapping = true;
    raw_opts.enable_time_calibration = false;
    raw_opts.enable_drift_calibration = false;
    raw_opts.enable_clustering = false;
    raw_opts.enable_tracking = false;
    raw_opts.enable_spectrum = false;
    gr::GrPipelineSession raw_session(bad_calib, raw_opts);
    (void)raw_session;
    raw_opts.enable_time_calibration = true;
    bool rejected_missing_offsets = false;
    try {
        gr::GrPipelineSession invalid(bad_calib, raw_opts);
    } catch (const std::invalid_argument&) {
        rejected_missing_offsets = true;
    }
    check(rejected_missing_offsets, "calibrated session must not assume VDC offsets");

    gr::Cluster c0{0, 10.0, 0.0, 2000.0, 0, 0};
    gr::Cluster c1{1, 10.0, 0.0, 2000.0, 0, 0};
    gr::Cluster c2{2, 10.0, 0.0, 2000.0, 0, 0};
    gr::Cluster c3{3, 10.0, 0.0, 2000.0, 0, 0};
    const std::array<const gr::Cluster*, 4> cs{{&c0, &c1, &c2, &c3}};
    bool threw_build = false;
    try {
        (void)gr::build_focal_track(cs, {0, 1, 2, 3}, {0, 1, 2, 3}, bad_calib, track_opts);
    } catch (const std::invalid_argument&) {
        threw_build = true;
    }
    check(threw_build, "C2: build_focal_track throws invalid_argument when !geometry.valid");
}

void test_m3_degenerate_track_and_nan_tilt() {
    TempDir td("gr_decode_test_pipeline_m3");
    const auto cp = gr::synth::create_synth_calib_dir(td.path / "calib");
    const auto cfg = gr::load_calib(cp.dir);

    gr::Cluster c0{0, cfg.calib.geometry.planes[0].center_wire, 0.0, 2000.0, 0, 0};
    gr::Cluster c1{1, cfg.calib.geometry.planes[1].center_wire, 0.0, 2000.0, 0, 0};
    gr::Cluster c2{2, cfg.calib.geometry.planes[2].center_wire, 0.0, 2000.0, 0, 0};
    gr::Cluster c3{3, cfg.calib.geometry.planes[3].center_wire, 0.0, 2000.0, 0, 0};
    const std::array<const gr::Cluster*, 4> cs{{&c0, &c1, &c2, &c3}};

    // Non-finite beam_tilt_deg rejected as configuration error
    auto nan_tilt = cfg.calib;
    nan_tilt.geometry.beam_tilt_deg = std::numeric_limits<double>::quiet_NaN();
    bool threw_nan_tilt = false;
    try {
        (void)gr::build_focal_track(cs, {0, 1, 2, 3}, {0, 1, 2, 3}, nan_tilt, cfg.pipeline_opts);
    } catch (const std::invalid_argument&) {
        threw_nan_tilt = true;
    }
    check(threw_nan_tilt, "M3: NaN beam_tilt_deg throws invalid_argument");

    // Degenerate zd ~= 0 (beam_tilt_deg = 90.0 with ax = 0.0) marks track_id = -1 with NaN slopes
    auto perp_tilt = cfg.calib;
    perp_tilt.geometry.beam_tilt_deg = 90.0;
    const gr::Track deg =
        gr::build_focal_track(cs, {0, 1, 2, 3}, {0, 1, 2, 3}, perp_tilt, cfg.pipeline_opts);
    check(deg.track_id == -1, "M3: degenerate zd==0 marks track_id == -1");
    check(std::isnan(deg.a_slope) && std::isnan(deg.b_slope), "M3: degenerate track sets NaN slopes");
    check(gr::select_best_track({&deg, 1}) == nullptr, "M3: degenerate track never selected as best");

    // Also test ax == 1.0 at beam_tilt_deg == 45.0 -> zd == 0.0
    auto tilt45 = cfg.calib;
    tilt45.geometry.beam_tilt_deg = 45.0;
    std::array<gr::Cluster, 4> c45{};
    for (std::size_t k = 0; k < 4; ++k) {
        const auto& p = tilt45.geometry.planes[k];
        const double pos_k = p.cos_angle * (1.0 * p.z_mm);
        c45[k] = gr::Cluster{static_cast<std::uint8_t>(k),
                             p.center_wire + (pos_k - p.offset_mm) / p.pitch_mm,
                             0.0, 2000.0, 0, 0};
    }
    const std::array<const gr::Cluster*, 4> cs45{{&c45[0], &c45[1], &c45[2], &c45[3]}};
    const gr::Track deg45 =
        gr::build_focal_track(cs45, {0, 1, 2, 3}, {0, 1, 2, 3}, tilt45, cfg.pipeline_opts);
    check(deg45.track_id == -1, "M3: ax=1 at 45deg (zd==0) marks track_id == -1");
    check(std::isnan(deg45.a_slope) && std::isnan(deg45.b_slope),
          "M3: ax=1 at 45deg sets NaN slopes");
}

void test_m8_cluster_combination_guard() {
    gr::PipelineOptions opts{};
    opts.cluster_min_hits = 2;
    opts.cluster_max_hits = 128;
    opts.cluster_min_wires = 3;
    opts.cluster_time_window_ns = 200.0;

    // 16 consecutive wires x 4 hits each = 4^16 * 2^15 evaluations (huge without guard).
    std::vector<gr::PlaneHit> hits;
    std::uint32_t idx = 0;
    for (int w = 0; w < 16; ++w) {
        for (int m = 0; m < 4; ++m) {
            gr::PlaneHit h{};
            h.plane = 0;
            h.wire = static_cast<std::int16_t>(10 + w);
            h.dt_ns = -50.0 + static_cast<double>(m);
            h.drift_mm = 1.0 + static_cast<double>(m);
            h.reference_ns = 2000.0;
            h.event_hit_index = idx++;
            hits.push_back(h);
        }
    }
    std::vector<gr::Cluster> clusters;
    std::vector<gr::ClusterMember> members;
    gr::clusterize_plane(0, hits, opts, clusters, members, 0);
    check(clusters.empty(), "M8: excessive wire x sign combination cluster aborts cleanly");
}

void test_h4_plastic_summary_overflow_and_ref_cap() {
    gr::DetectorCalib calib{};
    calib.plane_wire_starts = {0, 192, 400, 592};
    calib.pl_coincidence_ns = 20.0;
    calib.pl_ref_left_id = 0;
    calib.pl_ref_right_id = 1;
    calib.rf_enabled = true;

    // Construct >8 straight PMT hits on PS1 (left=10, right=1) and >32 RF hits (35)
    // to force fallback path and verify exact agreement with direct counting.
    std::vector<gr::CalibratedSignal> sigs;
    for (int i = 0; i < 10; ++i) {
        sigs.push_back(gr::CalibratedSignal{
            gr::signal_cat::kPlasticStraight, 0, 100.0 + static_cast<double>(i), 30.0, 0});
    }
    // Single right hit within coincidence of ALL 10 left hits => npair[0] == 10
    sigs.push_back(gr::CalibratedSignal{gr::signal_cat::kPlasticStraight, 1, 105.0, 40.0, 0});
    // PS2 unique pair
    sigs.push_back(gr::CalibratedSignal{gr::signal_cat::kPlasticStraight, 2, 200.0, 16.0, 0});
    sigs.push_back(gr::CalibratedSignal{gr::signal_cat::kPlasticStraight, 3, 204.0, 25.0, 0});
    // 35 RF hits (>32 forces RF fallback path)
    for (int i = 0; i < 35; ++i) {
        sigs.push_back(gr::CalibratedSignal{
            gr::signal_cat::kRf, 0, 150.0 + static_cast<double>(i), 10.0, 0});
    }

    const auto ps = gr::compute_plastic_summary(sigs, calib);
    check(ps.npair[0] == 10, "H4: fallback straight npair[0] == 10");
    check(std::isnan(ps.tot_geo_ns[0]) && std::isnan(ps.tdiff_ns[0]),
          "H4: fallback npair>1 yields NaN tot_geo/tdiff");
    check(ps.npair[1] == 1 && std::abs(ps.tot_geo_ns[1] - 20.0) < 1e-12 &&
              std::abs(ps.tdiff_ns[1] - (-4.0)) < 1e-12,
          "H4: fallback unique PS2 pair preserved");
    check(ps.rf_nhit == 35, "H4: fallback rf_nhit == 35");
    check(std::isnan(ps.rf_time_ns), "H4: rf_time_ns NaN when ref npair != 1");

    // Unique ref on custom pair (PS2) with >32 RF hits matches closest RF hit
    calib.pl_ref_left_id = 2;
    calib.pl_ref_right_id = 3;
    const auto ps2 = gr::compute_plastic_summary(sigs, calib);
    check(ps2.rf_nhit == 35, "H4: PS2 ref rf_nhit == 35");
    // t_ref = 202.0, closest RF is 184.0 => dt = -18.0
    check(std::abs(ps2.rf_time_ns - (184.0 - 202.0)) < 1e-12,
          "H4: RF fallback selects closest hit identically");

    // Verify kMaxReferencesPerEvent (4096) enforced in process_batch
    gr::PipelineOptions popts{};
    popts.enable_mapping = true;
    popts.enable_time_calibration = true;
    popts.enable_drift_calibration = false;
    popts.enable_clustering = false;
    popts.enable_tracking = false;
    popts.enable_spectrum = false;
    gr::EventBatch batch{};
    batch.event_index.push_back(42);
    batch.hbf_id.push_back(1);
    batch.trigger_time_4ns.push_back(0);
    batch.has_trigger.push_back(1);
    batch.run.push_back(0);
    batch.status_flags.push_back(0);
    batch.reference_count.push_back(0);
    batch.trigger_window_flags.push_back(0);
    batch.raw_hit_offsets.assign(2, 0);
    batch.signal_offsets.assign(1, 0);
    for (int i = 0; i < 65; ++i) {
        batch.signals.push_back(gr::CalibratedSignal{gr::signal_cat::kPlasticStraight, 2, 100.0, 20.0, 0});
    }
    for (int i = 0; i < 65; ++i) {
        batch.signals.push_back(gr::CalibratedSignal{gr::signal_cat::kPlasticStraight, 3, 100.0, 20.0, 0});
    }
    batch.signal_offsets.push_back(batch.signals.size());
    bool threw_ref_cap = false;
    try {
        gr::GrPipelineSession sess(calib, popts);
        sess.process_batch(batch);
    } catch (const std::runtime_error&) {
        threw_ref_cap = true;
    }
    check(threw_ref_cap, "H4: >4096 references in an event throws runtime_error");
}

void test_h2_out_of_plane_track_rejection() {
    TempDir td("gr_decode_test_pipeline_h2");
    const auto cp = gr::synth::create_synth_calib_dir(td.path / "calib");
    const auto cfg = gr::load_calib(cp.dir);

    auto make_track = [&](std::array<double, 4> pos_wires) {
        std::array<gr::Cluster, 4> cs_val{};
        for (std::size_t k = 0; k < 4; ++k) {
            cs_val[k] = gr::Cluster{static_cast<std::uint8_t>(k), pos_wires[k], 0.0, 2000.0, 0, 0};
        }
        const std::array<const gr::Cluster*, 4> cs{{&cs_val[0], &cs_val[1], &cs_val[2], &cs_val[3]}};
        return gr::build_focal_track(cs, {0, 1, 2, 3}, {0, 1, 2, 3}, cfg.calib, cfg.pipeline_opts);
    };

    const auto& planes = cfg.calib.geometry.planes;
    const std::array<double, 4> centers{{
        planes[0].center_wire, planes[1].center_wire, planes[2].center_wire, planes[3].center_wire}};

    // Extreme out-of-plane position (5000.0 when nwire = 192) still solves with SSR ~ 0,
    // but must be rejected (track_id == -1) while keeping finite ssr/kinematics.
    auto oob_pos = centers;
    oob_pos[0] = 5000.0;
    const gr::Track oob = make_track(oob_pos);
    check(oob.track_id == -1, "H2: pos_wire=5000 rejected with track_id == -1");
    check(std::isfinite(oob.ssr) && oob.ssr < cfg.pipeline_opts.track_max_ssr,
          "H2: out-of-plane track retains finite ssr < track_max_ssr");
    check(std::isfinite(oob.x_mm) && std::isfinite(oob.y_mm) &&
              std::isfinite(oob.a_slope) && std::isfinite(oob.b_slope),
          "H2: out-of-plane track keeps finite coordinates and slopes");

    // select_best_track must skip the rejected out-of-plane track even when the valid
    // in-plane track has slightly larger ssr.
    gr::Track valid_higher_ssr = make_track(centers);
    check(valid_higher_ssr.track_id == 1, "H2: center track accepted");
    valid_higher_ssr.ssr = oob.ssr + 0.25;
    check(valid_higher_ssr.ssr < cfg.pipeline_opts.track_max_ssr,
          "H2: valid test track ssr remains below track_max_ssr");
    const std::array<gr::Track, 2> both{{oob, valid_higher_ssr}};
    const gr::Track* picked = gr::select_best_track(both);
    check(picked != nullptr && picked->cluster_pos_wire[0] == centers[0],
          "H2: select_best_track skips out-of-plane track for valid in-plane track");

    // Exact boundary checks on plane 0 (nwire > 0).
    const double nwire0 = static_cast<double>(planes[0].nwire);
    check(nwire0 > 0.0, "H2: test geometry plane 0 has positive nwire");
    auto at_low = centers;
    at_low[0] = -0.5;
    auto at_high = centers;
    at_high[0] = nwire0 - 0.5;
    auto below_low = centers;
    below_low[0] = -0.51;
    auto above_high = centers;
    above_high[0] = nwire0 - 0.49;

    check(make_track(at_low).track_id == 1, "H2: pos_wire=-0.5 accepted");
    check(make_track(at_high).track_id == 1, "H2: pos_wire=nwire-0.5 accepted");
    check(make_track(below_low).track_id == -1, "H2: pos_wire=-0.51 rejected");
    check(make_track(above_high).track_id == -1, "H2: pos_wire=nwire-0.49 rejected");
}

void test_m1_symmetric_tie_break_deterministic() {
    // Symmetric 3-wire cluster (u = -1, 0, +1, d0 = d2 = 6.30863, d1 = 0.514732, like Run 8027 entry 82)
    // has tied sign masks under centered least squares.
    gr::PipelineOptions opts{};
    opts.cluster_min_hits = 2;
    opts.cluster_max_hits = 6;
    opts.cluster_min_wires = 3;
    opts.cluster_time_window_ns = 200.0;
    opts.cluster_pitch_factor = 10.0;

    std::vector<gr::PlaneHit> hits;
    const double drifts[3] = {6.30863, 0.514732, 6.30863};
    for (int i = 0; i < 3; ++i) {
        gr::PlaneHit h{};
        h.plane = 0;
        h.wire = static_cast<std::int16_t>(100 + i);
        h.dt_ns = -50.0;
        h.drift_mm = drifts[i];
        h.reference_ns = 2000.0;
        h.event_hit_index = static_cast<std::uint32_t>(i);
        hits.push_back(h);
    }

    std::vector<gr::Cluster> clusters;
    std::vector<gr::ClusterMember> members;
    gr::clusterize_plane(0, hits, opts, clusters, members, 0);
    check(clusters.size() == 1, "M1: symmetric 3-wire cluster produces one cluster");
    const auto& c = clusters[0];
    check(std::isfinite(c.pos_wire) && std::isfinite(c.angle),
          "M1: symmetric 3-wire cluster produces finite pos_wire and angle");
    check(c.member_end - c.member_begin == 3, "M1: symmetric 3-wire cluster has 3 members");

    // Re-running must yield bit-identical results and deterministically pick the first tied sign mask.
    std::vector<gr::Cluster> clusters2;
    std::vector<gr::ClusterMember> members2;
    gr::clusterize_plane(0, hits, opts, clusters2, members2, 0);
    check(clusters2.size() == 1, "M1: second fit succeeds");
    check(c.pos_wire == clusters2[0].pos_wire && c.angle == clusters2[0].angle,
          "M1: repeated fit is bit-identical");
    check(members[0].signed_drift_mm == drifts[0] &&
              members[1].signed_drift_mm == -drifts[1] &&
              members[2].signed_drift_mm == -drifts[2],
          "M1: first tied sign mask (+d0, -d1, -d2) chosen deterministically");
}

} // namespace

int main() {
    test_select_best_track();
    test_clusterize_translation_invariance();
    test_full_pipeline_plastic_rf_kinematics_and_pileup();
    test_c2_invalid_geometry_rejected();
    test_m3_degenerate_track_and_nan_tilt();
    test_m8_cluster_combination_guard();
    test_h4_plastic_summary_overflow_and_ref_cap();
    test_h2_out_of_plane_track_rejection();
    test_m1_symmetric_tie_break_deterministic();
    std::cout << "test_pipeline OK\n";
    return 0;
}
