#pragma once

#ifndef GR_DETAIL_DEF
#define GR_DETAIL_DEF
#endif

#include "../pipeline.hpp"
#include "../quality.hpp"
#include "../storage.hpp"
#include "../xt_calib.hpp"
#include "event_copy.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <memory>
#include <numeric>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace gr {

GR_DETAIL_DEF const char* xt_method_name(XtMethod m) noexcept {
    switch (m) {
    case XtMethod::Integral: return "integral";
    case XtMethod::SmoothedIntegral: return "smoothed_integral";
    case XtMethod::ResidualIterative: return "residual_iterative";
    }
    return "unknown";
}

GR_DETAIL_DEF const char* drift_polarity_name(DriftPolarity p) noexcept {
    switch (p) {
    case DriftPolarity::IncreasingWithDt: return "increasing";
    case DriftPolarity::DecreasingWithDt: return "decreasing";
    }
    return "unknown";
}

namespace detail::xt_calib {

inline void require_xt(bool ok, const std::string& msg) {
    if (!ok) throw std::runtime_error("X-t calibration error: " + msg);
}

// Centered linear fit helper for cluster residual evaluation (0-based wires).
inline bool fit_cluster_line_centered(Span<const ClusterMember> members,
                                      double& x_mean_out,
                                      double& y_mean_out,
                                      double& slope_out) noexcept {
    const std::size_t k = members.size();
    if (k < 2) return false;
    double x_sum = 0.0;
    double y_sum = 0.0;
    for (const auto& mem : members) {
        x_sum += static_cast<double>(mem.wire);
        y_sum += mem.signed_drift_mm;
    }
    const double inv_k = 1.0 / static_cast<double>(k);
    const double x_mean = x_sum * inv_k;
    const double y_mean = y_sum * inv_k;
    double suu = 0.0;
    double suy = 0.0;
    for (const auto& mem : members) {
        const double u = static_cast<double>(mem.wire) - x_mean;
        suu += u * u;
        suy += u * mem.signed_drift_mm;
    }
    if (suu == 0.0) return false;
    x_mean_out = x_mean;
    y_mean_out = y_mean;
    slope_out = suy / suu;
    return true;
}

struct HoldoutAccumulator {
    std::uint64_t evaluated_events{0};
    std::uint64_t unique_ref_events{0};
    std::uint64_t tracked_ref_events{0};
    std::uint64_t reconstructed_track_count{0};
    std::array<double, 4> sum_sq{};
    std::array<std::uint64_t, 4> n_pts{};
    std::array<std::int64_t, 1202> spectrum{};
    std::array<double, 1202> sum_x{};
    std::array<double, 1202> sum_x2{};

    void ingest_analyzed_batch(const EventBatch& eval,
                               std::uint64_t& global_ev_cursor,
                               const std::function<bool(std::uint64_t)>& accept_ev,
                               const PipelineOptions& eval_opts) {
        for (std::size_t ev = 0; ev < eval.num_events(); ++ev) {
            const std::uint64_t gid = global_ev_cursor++;
            if (!accept_ev(gid)) continue;
            ++evaluated_events;
            if (eval.reference_count[ev] == 1) ++unique_ref_events;
            tracked_ref_events += reconstructed_reference_event(eval, ev) ? 1u : 0u;

            const auto cls = eval.event_clusters(ev);
            for (const auto& cl : cls) {
                if (cl.member_end <= cl.member_begin) continue;
                const std::size_t k = cl.member_end - cl.member_begin;
                if (k < 3) continue;
                const Span<const ClusterMember> mems(
                    eval.cluster_members.data() + cl.member_begin, k);
                double x_mean = 0.0, y_mean = 0.0, slope = 0.0;
                if (!fit_cluster_line_centered(mems, x_mean, y_mean, slope)) continue;
                for (const auto& mem : mems) {
                    const double u = static_cast<double>(mem.wire) - x_mean;
                    const double r = (mem.signed_drift_mm - y_mean) - slope * u;
                    sum_sq[cl.plane] += r * r;
                    n_pts[cl.plane] += 1;
                }
            }

            const auto ev_tracks = eval.event_tracks(ev);
            reconstructed_track_count += ev_tracks.size();
            if (const Track* best = select_best_track(ev_tracks)) {
                const double thx = best->thx_deg();
                const double y_proj = best->y_mm + eval_opts.y_proj_z_mm * best->b_slope;
                if (thx > eval_opts.thx_min_deg && thx < eval_opts.thx_max_deg &&
                    y_proj > eval_opts.y_min_mm && y_proj < eval_opts.y_max_mm) {
                    if (best->x_mm >= -600.0 && best->x_mm < 600.0) {
                        const auto slot = static_cast<std::size_t>(std::floor(best->x_mm + 600.0)) + 1;
                        ++spectrum[slot];
                        sum_x[slot] += best->x_mm;
                        sum_x2[slot] += best->x_mm * best->x_mm;
                    }
                }
            }
        }
    }

    XtHoldoutMetrics finalize(std::optional<std::size_t> baseline_bin = {}) const {
        XtHoldoutMetrics m{};
        m.evaluated_events = evaluated_events;
        m.reconstructed_track_count = reconstructed_track_count;
        m.unique_reference_events = unique_ref_events;
        m.tracked_reference_events = tracked_ref_events;
        m.track_efficiency =
            unique_ref_events > 0
                ? (static_cast<double>(tracked_ref_events) / static_cast<double>(unique_ref_events))
                : 0.0;
        for (std::size_t p = 0; p < 4; ++p) {
            m.plane_cluster_rms_mm[p] =
                n_pts[p] > 0 ? std::sqrt(sum_sq[p] / static_cast<double>(n_pts[p])) : 0.0;
        }
        // Compare the same 21 one-mm bins, retaining only moments.
        if (baseline_bin) {
            m.peak_bin = *baseline_bin;
        } else {
            for (std::size_t b = 1; b <= 1200; ++b) {
                if (spectrum[b] > spectrum[m.peak_bin]) m.peak_bin = b;
            }
        }
        if (m.peak_bin) {
            double sx = 0.0, sxx = 0.0;
            const auto first = m.peak_bin > 10 ? m.peak_bin - 10 : 1;
            const auto last = std::min<std::size_t>(1200, m.peak_bin + 10);
            for (std::size_t b = first; b <= last; ++b) {
                sx += sum_x[b];
                sxx += sum_x2[b];
                m.peak_entries += static_cast<std::uint64_t>(spectrum[b]);
            }
            if (m.peak_entries > 1) {
                const double inv_n = 1.0 / static_cast<double>(m.peak_entries);
                const double mean = sx * inv_n;
                m.focal_x_peak_rms_mm = std::sqrt(std::max(0.0, sxx * inv_n - mean * mean));
            }
        }
        return m;
    }
};

inline void build_tables_from_histograms(XtCalibrationResult& res,
                                         const std::array<std::vector<std::uint64_t>, 4>& wire_counts) {
    const auto& cfg = res.config;
    for (std::size_t p = 0; p < 4; ++p) {
        auto& diag = res.plane_diagnostics[p];
        diag.max_drift_mm = cfg.max_drift_mm[p];
        require_xt(diag.max_drift_mm > 0.0, "max_drift_mm must be positive");
        require_xt(diag.in_gate_hits >= cfg.min_hits_per_plane,
                   "insufficient statistics on plane " + diag.plane_name + ": got " +
                       std::to_string(diag.in_gate_hits) + " hits (< min_hits_per_plane=" +
                       std::to_string(cfg.min_hits_per_plane) + ")");

        const auto& wc = wire_counts[p];
        const double mean_w = static_cast<double>(diag.in_gate_hits) / static_cast<double>(wc.size());
        double var_w = 0.0;
        for (std::uint64_t c : wc) {
            const double d = static_cast<double>(c) - mean_w;
            var_w += d * d;
        }
        var_w /= static_cast<double>(wc.size());
        diag.wire_occupancy_cv = mean_w > 0.0 ? (std::sqrt(var_w) / mean_w) : 0.0;
        diag.cv_threshold = cfg.illumination_cv_threshold;
        diag.illumination_warning = (diag.wire_occupancy_cv > cfg.illumination_cv_threshold);

        std::vector<double> rates(cfg.num_bins, 0.0);
        for (std::size_t b = 0; b < cfg.num_bins; ++b) {
            rates[b] = static_cast<double>(res.raw_histograms[p][b]);
        }

        if (cfg.method == XtMethod::SmoothedIntegral || cfg.method == XtMethod::ResidualIterative) {
            std::vector<double> clipped = rates;
            for (std::size_t b = 1; b + 1 < cfg.num_bins; ++b) {
                const double nbr = 0.5 * (rates[b - 1] + rates[b + 1]);
                if (nbr > 0.0 && rates[b] > 5.0 * nbr + 10.0) {
                    clipped[b] = 2.0 * nbr;
                }
            }
            std::vector<double> smooth = clipped;
            for (std::size_t b = 1; b + 1 < cfg.num_bins; ++b) {
                smooth[b] = 0.25 * clipped[b - 1] + 0.5 * clipped[b] + 0.25 * clipped[b + 1];
            }
            rates = std::move(smooth);
        }

        const double total_weight = std::accumulate(rates.begin(), rates.end(), 0.0);
        require_xt(total_weight > 0.0, "zero total weight in X-t histogram");

        auto& tbl = res.tables[p];
        tbl.time_ns.resize(cfg.num_bins);
        tbl.length_cm.resize(cfg.num_bins);
        const double max_cm = cfg.max_drift_mm[p] / 10.0;

        if (cfg.polarity == DriftPolarity::IncreasingWithDt) {
            double cum = 0.0;
            for (std::size_t b = 0; b < cfg.num_bins; ++b) {
                cum += rates[b];
                tbl.time_ns[b] = cfg.t_min_ns + static_cast<double>(b + 1) * cfg.bin_width_ns;
                tbl.length_cm[b] = std::min(max_cm, max_cm * (cum / total_weight));
                if (b > 0) {
                    require_xt(tbl.time_ns[b] > tbl.time_ns[b - 1], "X-t knot X must be strictly increasing");
                    tbl.length_cm[b] = std::max(tbl.length_cm[b], tbl.length_cm[b - 1]);
                }
            }
            tbl.length_cm.back() = max_cm;
        } else {
            std::vector<double> rev_cum(cfg.num_bins, 0.0);
            double cum = 0.0;
            for (std::size_t rev = cfg.num_bins; rev > 0; --rev) {
                const std::size_t b = rev - 1;
                tbl.time_ns[b] = cfg.t_min_ns + static_cast<double>(b + 1) * cfg.bin_width_ns;
                rev_cum[b] = cum;
                cum += rates[b];
            }
            for (std::size_t b = 0; b < cfg.num_bins; ++b) {
                tbl.length_cm[b] = std::clamp(max_cm * (rev_cum[b] / total_weight), 0.0, max_cm);
                if (b > 0) {
                    require_xt(tbl.time_ns[b] > tbl.time_ns[b - 1], "X-t knot X must be strictly increasing");
                    tbl.length_cm[b] = std::min(tbl.length_cm[b], tbl.length_cm[b - 1]);
                }
            }
            tbl.length_cm.front() = max_cm;
            tbl.length_cm.back() = 0.0;
        }
        tbl.index_grid();
    }
}

inline void accumulate_residual_correction_batch(
    const EventBatch& iter_batch,
    const XtGenConfig& cfg,
    std::uint64_t& global_ev_cursor,
    const std::function<bool(std::uint64_t)>& accept_ev,
    std::array<std::vector<double>, 4>& delta_sum,
    std::array<std::vector<std::uint64_t>, 4>& delta_cnt) {
    const double t_max = cfg.t_min_ns + static_cast<double>(cfg.num_bins) * cfg.bin_width_ns;
    for (std::size_t ev = 0; ev < iter_batch.num_events(); ++ev) {
        const std::uint64_t gid = global_ev_cursor++;
        if (!accept_ev(gid)) continue;
        for (const auto& cl : iter_batch.event_clusters(ev)) {
            const std::size_t k = cl.member_end - cl.member_begin;
            if (k < 4) continue;
            const Span<const ClusterMember> mems(
                iter_batch.cluster_members.data() + cl.member_begin, k);
            double x_mean = 0.0, y_mean = 0.0, slope = 0.0;
            if (!fit_cluster_line_centered(mems, x_mean, y_mean, slope)) continue;
            for (const auto& mem : mems) {
                if (mem.dt_ns < cfg.t_min_ns || mem.dt_ns >= t_max) continue;
                const auto b = std::min<std::size_t>(
                    cfg.num_bins - 1,
                    static_cast<std::size_t>(std::floor((mem.dt_ns - cfg.t_min_ns) / cfg.bin_width_ns)));
                const double u = static_cast<double>(mem.wire) - x_mean;
                const double pred_abs_mm = std::abs(y_mean + slope * u);
                const double meas_abs_mm = std::abs(mem.signed_drift_mm);
                delta_sum[cl.plane][b] += (pred_abs_mm - meas_abs_mm) / 10.0;
                delta_cnt[cl.plane][b] += 1;
            }
        }
    }
}

inline void apply_residual_correction(XtCalibrationResult& res,
                                      const std::array<std::vector<double>, 4>& delta_sum,
                                      const std::array<std::vector<std::uint64_t>, 4>& delta_cnt) {
    const auto& cfg = res.config;
    for (std::size_t p = 0; p < 4; ++p) {
        const double max_cm = cfg.max_drift_mm[p] / 10.0;
        auto& y = res.tables[p].length_cm;
        if (cfg.polarity == DriftPolarity::IncreasingWithDt) {
            for (std::size_t b = 0; b + 1 < cfg.num_bins; ++b) {
                if (delta_cnt[p][b] >= 5) {
                    const double corr = 0.5 * (delta_sum[p][b] / static_cast<double>(delta_cnt[p][b]));
                    y[b] = std::clamp(y[b] + corr, 0.0, max_cm);
                }
                if (b > 0) y[b] = std::max(y[b], y[b - 1]);
            }
            y.back() = max_cm;
        } else {
            for (std::size_t b = 1; b < cfg.num_bins; ++b) {
                if (delta_cnt[p][b] >= 5) {
                    const double corr = 0.5 * (delta_sum[p][b] / static_cast<double>(delta_cnt[p][b]));
                    y[b] = std::clamp(y[b] + corr, 0.0, max_cm);
                }
                y[b] = std::min(y[b], y[b - 1]);
            }
            y.front() = max_cm;
            y.back() = 0.0;
        }
    }
}

inline XtGenConfig resolve_effective_xt_config(const XtGenConfig& raw_cfg, const DetectorCalib& calib) {
    XtGenConfig cfg = raw_cfg;
    require_xt(cfg.bin_width_ns > 0.0, "invalid X-t bin_width_ns");
    const bool default_grid =
        (std::abs(raw_cfg.t_min_ns - (-249.9)) < 1e-12 && raw_cfg.num_bins == 1500);
    const bool custom_calib_dt =
        (std::abs(calib.vdc_dt_min_ns - (-250.0)) > 1e-12 ||
         std::abs(calib.vdc_dt_max_ns - 50.0) > 1e-12 ||
         calib.vdc_dt_nbins != 1500);
    if (default_grid && custom_calib_dt) {
        const double span = calib.vdc_dt_max_ns - calib.vdc_dt_min_ns;
        const std::size_t nbins = (calib.vdc_dt_nbins >= 10) ? calib.vdc_dt_nbins : 1500;
        const double bw = span / static_cast<double>(nbins);
        require_xt(span > 0.0 && bw > 0.0,
                   "vdc_dt_ns range is invalid for X-t table generation");
        cfg.bin_width_ns = bw;
        cfg.t_min_ns = calib.vdc_dt_min_ns + 0.5 * cfg.bin_width_ns;
        cfg.num_bins = nbins;
    }
    require_xt(cfg.num_bins >= 10, "invalid X-t grid parameters");
    return cfg;
}

inline PipelineOptions make_xt_eval_pipeline_opts(const XtGenConfig& cfg) {
    PipelineOptions popts = cfg.eval_pipeline_opts.value_or(PipelineOptions{});
    popts.allow_run_mismatch = cfg.allow_run_mismatch;
    popts.enable_mapping = true;
    popts.enable_time_calibration = true;
    popts.enable_drift_calibration = true;
    popts.enable_clustering = true;
    popts.enable_tracking = true;
    popts.enable_spectrum = true;
    popts.prune = OutputPruneOptions{true, true, true, false};
    return popts;
}

} // namespace detail::xt_calib

GR_DETAIL_DEF XtCalibrationResult generate_and_evaluate_xt(const EventBatch& fit_events,
                                                           const EventBatch& holdout_events,
                                                           const DetectorCalib& baseline_calib,
                                                           const XtGenConfig& raw_cfg) {
    if (!baseline_calib.geometry.valid) {
        throw std::invalid_argument(
            "X-t calibration requires valid detector geometry (geometry.yaml + plane.yaml)");
    }
    const XtGenConfig cfg = detail::xt_calib::resolve_effective_xt_config(raw_cfg, baseline_calib);

    EventBatch work = fit_events;
    PipelineOptions prep_opts{};
    prep_opts.allow_run_mismatch = cfg.allow_run_mismatch;
    prep_opts.enable_drift_calibration = false;
    prep_opts.enable_clustering = false;
    prep_opts.enable_tracking = false;
    prep_opts.enable_spectrum = false;
    run_gr_physics_pipeline(work, baseline_calib, prep_opts);

    static constexpr const char* kPlaneNames[4] = {"x1", "u1", "x2", "u2"};
    const double t_max = cfg.t_min_ns + static_cast<double>(cfg.num_bins) * cfg.bin_width_ns;

    XtCalibrationResult res{};
    res.config = cfg;
    res.source_run = work.provenance.run;
    if (res.source_run != 0) res.source_runs.push_back(res.source_run);

    std::array<std::vector<std::uint64_t>, 4> wire_counts;
    for (std::size_t p = 0; p < 4; ++p) {
        res.raw_histograms[p].assign(cfg.num_bins, 0);
        res.plane_diagnostics[p].plane_name = kPlaneNames[p];
        const int nw = std::max(1, baseline_calib.geometry.planes[p].nwire);
        wire_counts[p].assign(static_cast<std::size_t>(nw), 0);
    }

    for (std::size_t ev = 0; ev < work.num_events(); ++ev) {
        if (cfg.require_unique_reference && work.reference_count[ev] != 1) continue;
        for (const auto& ph : work.event_plane_hits(ev)) {
            auto& diag = res.plane_diagnostics[ph.plane];
            if (ph.dt_ns < cfg.t_min_ns) { ++diag.underflow_hits; continue; }
            if (ph.dt_ns >= t_max) { ++diag.overflow_hits; continue; }
            const auto b = std::min<std::size_t>(
                cfg.num_bins - 1,
                static_cast<std::size_t>(std::floor((ph.dt_ns - cfg.t_min_ns) / cfg.bin_width_ns)));
            res.raw_histograms[ph.plane][b] += 1;
            ++diag.in_gate_hits;
            if (ph.wire >= 0 && static_cast<std::size_t>(ph.wire) < wire_counts[ph.plane].size()) {
                wire_counts[ph.plane][static_cast<std::size_t>(ph.wire)] += 1;
            }
        }
    }

    detail::xt_calib::build_tables_from_histograms(res, wire_counts);
    const PipelineOptions eval_opts = detail::xt_calib::make_xt_eval_pipeline_opts(cfg);

    if (cfg.method == XtMethod::ResidualIterative) {
        DetectorCalib iter_calib = baseline_calib;
        iter_calib.drift_tables = res.tables;
        EventBatch iter_batch = fit_events;
        run_gr_physics_pipeline(iter_batch, iter_calib, eval_opts);

        std::array<std::vector<double>, 4> delta_sum;
        std::array<std::vector<std::uint64_t>, 4> delta_cnt;
        for (std::size_t p = 0; p < 4; ++p) {
            delta_sum[p].assign(cfg.num_bins, 0.0);
            delta_cnt[p].assign(cfg.num_bins, 0);
        }
        std::uint64_t cur = 0;
        detail::xt_calib::accumulate_residual_correction_batch(
            iter_batch, cfg, cur, [](std::uint64_t) { return true; }, delta_sum, delta_cnt);
        detail::xt_calib::apply_residual_correction(res, delta_sum, delta_cnt);
    }

    if (holdout_events.num_events() > 0) {
        EventBatch base_eval = holdout_events;
        run_gr_physics_pipeline(base_eval, baseline_calib, eval_opts);
        detail::xt_calib::HoldoutAccumulator base_acc;
        std::uint64_t cur_b = 0;
        base_acc.ingest_analyzed_batch(base_eval, cur_b, [](std::uint64_t) { return true; }, eval_opts);
        res.baseline_holdout = base_acc.finalize();

        DetectorCalib cand_calib = baseline_calib;
        cand_calib.drift_tables = res.tables;
        EventBatch cand_eval = holdout_events;
        run_gr_physics_pipeline(cand_eval, cand_calib, eval_opts);
        detail::xt_calib::HoldoutAccumulator cand_acc;
        std::uint64_t cur_c = 0;
        cand_acc.ingest_analyzed_batch(cand_eval, cur_c, [](std::uint64_t) { return true; }, eval_opts);
        res.candidate_holdout = cand_acc.finalize(res.baseline_holdout.peak_bin);
    }
    return res;
}

GR_DETAIL_DEF XtCalibrationResult generate_and_evaluate_xt_streaming(
    Span<const std::filesystem::path> input_paths,
    const DetectorCalib& baseline_calib,
    const XtGenConfig& raw_cfg,
    std::size_t micro_batch_events) {
    if (!baseline_calib.geometry.valid) {
        throw std::invalid_argument(
            "X-t calibration requires valid detector geometry (geometry.yaml + plane.yaml)");
    }
    detail::xt_calib::require_xt(!input_paths.empty(), "at least one input file is required for X-t calibration");
    const XtGenConfig cfg = detail::xt_calib::resolve_effective_xt_config(raw_cfg, baseline_calib);
    static constexpr const char* kPlaneNames[4] = {"x1", "u1", "x2", "u2"};
    const double t_max = cfg.t_min_ns + static_cast<double>(cfg.num_bins) * cfg.bin_width_ns;

    XtCalibrationResult res{};
    res.config = cfg;
    std::array<std::vector<std::uint64_t>, 4> wire_counts;
    for (std::size_t p = 0; p < 4; ++p) {
        res.raw_histograms[p].assign(cfg.num_bins, 0);
        res.plane_diagnostics[p].plane_name = kPlaneNames[p];
        const int nw = std::max(1, baseline_calib.geometry.planes[p].nwire);
        wire_counts[p].assign(static_cast<std::size_t>(nw), 0);
    }

    auto selected = [](std::uint64_t) noexcept { return true; };

    EventBuilderOptions eb_opts{};
    eb_opts.before_ticks_4ns = baseline_calib.slicer_before_ticks;
    eb_opts.after_ticks_4ns = baseline_calib.slicer_after_ticks;
    eb_opts.full_hw_trigger = baseline_calib.full_hw_trigger;
    eb_opts.hbf_order = baseline_calib.hbf_order;
    eb_opts.full_hbf = baseline_calib.full_hbf;
    eb_opts.calib = &baseline_calib;

    PipelineOptions prep_opts{};
    prep_opts.allow_run_mismatch = cfg.allow_run_mismatch;
    prep_opts.enable_drift_calibration = false;
    prep_opts.enable_clustering = false;
    prep_opts.enable_tracking = false;
    prep_opts.enable_spectrum = false;
    prep_opts.prune = OutputPruneOptions{true, true, false, false};

    // Split 80/20 deterministically on the global input ordinal before reconstruction.
    auto scan = [&](const auto& path, std::uint64_t& ordinal, bool holdout, auto consume) {
        EventBatch subset;
        return stream_event_batches(path, [&](EventBatch& input) {
            subset.clear_keep_capacity();
            subset.provenance = input.provenance;
            for (std::size_t ev = 0; ev < input.num_events(); ++ev) {
                if ((ordinal++ % 5 == 4) == holdout) {
                    detail::storage::copy_single_event(input, ev, input.event_index[ev], subset);
                }
            }
            if (subset.num_events()) consume(subset);
        }, eb_opts, micro_batch_events);
    };

    const PipelineOptions eval_opts = detail::xt_calib::make_xt_eval_pipeline_opts(cfg);
    detail::xt_calib::HoldoutAccumulator base_acc;
    std::uint64_t base_id = 0;
    std::uint64_t global_ev_p1 = 0;
    for (const auto& input_path : input_paths) {
        GrPipelineSession prep(baseline_calib, prep_opts);
        GrPipelineSession base(baseline_calib, eval_opts);
        EventBatch fit_subset;
        EventBatch holdout_subset;
        const auto p1 = stream_event_batches(input_path, [&](EventBatch& input) {
            fit_subset.clear_keep_capacity();
            fit_subset.provenance = input.provenance;
            holdout_subset.clear_keep_capacity();
            holdout_subset.provenance = input.provenance;
            for (std::size_t ev = 0; ev < input.num_events(); ++ev) {
                if (global_ev_p1++ % 5 == 4) {
                    detail::storage::copy_single_event(input, ev, input.event_index[ev], holdout_subset);
                } else {
                    detail::storage::copy_single_event(input, ev, input.event_index[ev], fit_subset);
                }
            }
            if (fit_subset.num_events()) {
                prep.process_batch(fit_subset);
                for (std::size_t ev = 0; ev < fit_subset.num_events(); ++ev) {
                    if (cfg.require_unique_reference && fit_subset.reference_count[ev] != 1) continue;
                    for (const auto& ph : fit_subset.event_plane_hits(ev)) {
                        auto& diag = res.plane_diagnostics[ph.plane];
                        if (ph.dt_ns < cfg.t_min_ns) { ++diag.underflow_hits; continue; }
                        if (ph.dt_ns >= t_max) { ++diag.overflow_hits; continue; }
                        const auto b = std::min<std::size_t>(
                            cfg.num_bins - 1,
                            static_cast<std::size_t>(std::floor((ph.dt_ns - cfg.t_min_ns) / cfg.bin_width_ns)));
                        res.raw_histograms[ph.plane][b] += 1;
                        ++diag.in_gate_hits;
                        if (ph.wire >= 0 && static_cast<std::size_t>(ph.wire) < wire_counts[ph.plane].size()) {
                            wire_counts[ph.plane][static_cast<std::size_t>(ph.wire)] += 1;
                        }
                    }
                }
            }
            if (holdout_subset.num_events()) {
                base.process_batch(holdout_subset);
                base_acc.ingest_analyzed_batch(holdout_subset, base_id, selected, eval_opts);
            }
        }, eb_opts, micro_batch_events);
        if (p1.container.run != 0) {
            if (res.source_run == 0) res.source_run = p1.container.run;
            if (std::find(res.source_runs.begin(), res.source_runs.end(), p1.container.run) ==
                res.source_runs.end()) {
                res.source_runs.push_back(p1.container.run);
            }
        }
    }

    detail::xt_calib::build_tables_from_histograms(res, wire_counts);

    // Optional Pass 1.5: O(1)-RAM residual iterative refinement on fit events.
    if (cfg.method == XtMethod::ResidualIterative) {
        DetectorCalib iter_calib = baseline_calib;
        iter_calib.drift_tables = res.tables;
        std::array<std::vector<double>, 4> delta_sum;
        std::array<std::vector<std::uint64_t>, 4> delta_cnt;
        for (std::size_t p = 0; p < 4; ++p) {
            delta_sum[p].assign(cfg.num_bins, 0.0);
            delta_cnt[p].assign(cfg.num_bins, 0);
        }
        std::uint64_t ordinal = 0;
        std::uint64_t selected_id = 0;
        for (const auto& path : input_paths) {
            GrPipelineSession iter(iter_calib, eval_opts);
            scan(path, ordinal, false, [&](EventBatch& batch) {
                iter.process_batch(batch);
                detail::xt_calib::accumulate_residual_correction_batch(
                    batch, cfg, selected_id, selected, delta_sum, delta_cnt);
            });
        }
        detail::xt_calib::apply_residual_correction(res, delta_sum, delta_cnt);
    }

    // Pass 2: 20% holdout candidate evaluation (baseline already accumulated in Pass 1).
    detail::xt_calib::HoldoutAccumulator cand_acc;
    DetectorCalib cand_calib = baseline_calib;
    cand_calib.drift_tables = res.tables;
    std::uint64_t ordinal = 0;
    std::uint64_t cand_id = 0;
    for (const auto& path : input_paths) {
        GrPipelineSession cand(cand_calib, eval_opts);
        scan(path, ordinal, true, [&](EventBatch& batch) {
            cand.process_batch(batch);
            cand_acc.ingest_analyzed_batch(batch, cand_id, selected, eval_opts);
        });
    }
    res.baseline_holdout = base_acc.finalize();
    res.candidate_holdout = cand_acc.finalize(res.baseline_holdout.peak_bin);
    return res;
}

GR_DETAIL_DEF XtCalibrationResult generate_and_evaluate_xt_streaming(
    const std::filesystem::path& input_path,
    const DetectorCalib& baseline_calib,
    const XtGenConfig& raw_cfg,
    std::size_t micro_batch_events) {
    return generate_and_evaluate_xt_streaming(
        Span<const std::filesystem::path>(&input_path, 1), baseline_calib, raw_cfg, micro_batch_events);
}

GR_DETAIL_DEF void save_xt_tables(const XtCalibrationResult& result,
                                  const std::filesystem::path& out_dir,
                                  bool allow_overwrite,
                                  Span<const std::filesystem::path> protected_paths) {
    static constexpr const char* kNames[4] = {"x1", "u1", "x2", "u2"};

    // Validate all four tables before touching the filesystem.
    for (std::size_t p = 0; p < 4; ++p) {
        const auto& tbl = result.tables[p];
        detail::xt_calib::require_xt(
            tbl.time_ns.size() >= 2 && tbl.time_ns.size() == tbl.length_cm.size(),
            std::string("invalid drift table size for plane ") + kNames[p]);
        for (std::size_t i = 0; i < tbl.time_ns.size(); ++i) {
            detail::xt_calib::require_xt(
                std::isfinite(tbl.time_ns[i]) && std::isfinite(tbl.length_cm[i]),
                std::string("non-finite drift table entry for plane ") + kNames[p] +
                    " at index " + std::to_string(i));
            if (i > 0) {
                detail::xt_calib::require_xt(
                    tbl.time_ns[i] > tbl.time_ns[i - 1],
                    std::string("drift table time_ns must be strictly increasing for plane ") +
                        kNames[p] + " at index " + std::to_string(i));
            }
        }
    }

    std::error_code sym_ec;
    const auto sym_st = std::filesystem::symlink_status(out_dir, sym_ec);
    if (sym_ec && sym_ec != std::errc::no_such_file_or_directory) {
        detail::xt_calib::require_xt(false,
                                     "cannot inspect X-t output directory '" + out_dir.string() +
                                         "': " + sym_ec.message());
    }
    detail::xt_calib::require_xt(!std::filesystem::is_symlink(sym_st),
                                 "refusing to write X-t tables through symbolic link: " + out_dir.string());

    std::array<std::filesystem::path, 4> target_paths;
    for (std::size_t p = 0; p < 4; ++p) {
        target_paths[p] = out_dir / (std::string(kNames[p]) + ".dat");
    }

    std::error_code dir_ec;
    const bool dir_exists = std::filesystem::exists(out_dir, dir_ec);
    if (dir_ec && dir_ec != std::errc::no_such_file_or_directory) {
        detail::xt_calib::require_xt(false,
                                     "cannot inspect X-t output directory '" + out_dir.string() +
                                         "': " + dir_ec.message());
    }
    if (dir_exists) {
        detail::xt_calib::require_xt(std::filesystem::is_directory(out_dir),
                                     "refusing to write X-t tables to non-directory path: " + out_dir.string());
        for (std::size_t p = 0; p < 4; ++p) {
            const auto& fpath = target_paths[p];
            std::error_code fs_ec;
            const auto fst = std::filesystem::symlink_status(fpath, fs_ec);
            if (fs_ec && fs_ec != std::errc::no_such_file_or_directory) {
                detail::xt_calib::require_xt(false,
                                             "cannot inspect X-t target '" + fpath.string() +
                                                 "': " + fs_ec.message());
            }
            const bool target_missing =
                (!std::filesystem::exists(fst) && !std::filesystem::is_symlink(fst)) ||
                fs_ec == std::errc::no_such_file_or_directory;
            if (target_missing) continue;
            detail::xt_calib::require_xt(!std::filesystem::is_symlink(fst),
                                         "refusing to write X-t table through symbolic link: " + fpath.string());
            detail::xt_calib::require_xt(!std::filesystem::is_directory(fst),
                                         "refusing to overwrite directory with X-t table: " + fpath.string());
            for (const auto& prot : protected_paths) {
                if (prot.empty()) continue;
                std::error_code pe_ec;
                const bool prot_exists = std::filesystem::exists(prot, pe_ec);
                if (pe_ec && pe_ec != std::errc::no_such_file_or_directory) {
                    detail::xt_calib::require_xt(false,
                                                 "cannot inspect protected path '" + prot.string() +
                                                     "': " + pe_ec.message());
                }
                if (!prot_exists) continue;
                std::error_code eq_ec;
                const bool same = std::filesystem::equivalent(fpath, prot, eq_ec);
                detail::xt_calib::require_xt(!eq_ec && !same,
                                             "refusing to overwrite protected path '" + prot.string() +
                                                 "' with X-t table '" + fpath.string() + "'");
            }
        }
        detail::xt_calib::require_xt(allow_overwrite,
                                     "refusing to overwrite existing X-t directory: " + out_dir.string() +
                                         " (pass --force to overwrite)");
    } else {
        std::filesystem::create_directories(out_dir);
    }

    std::array<std::unique_ptr<AtomicOutputFile>, 4> staged;
    for (std::size_t p = 0; p < 4; ++p) {
        const std::filesystem::path& fpath = target_paths[p];
        staged[p] = std::make_unique<AtomicOutputFile>(fpath, allow_overwrite);
        std::vector<char> io_buf;
        std::ofstream out;
        staged[p]->open_ofstream(out, io_buf, 64 * 1024);
        const auto& tbl = result.tables[p];
        out << tbl.time_ns.size() << '\n';
        out << std::setprecision(17);
        for (std::size_t i = 0; i < tbl.time_ns.size(); ++i) {
            out << tbl.time_ns[i] << ' ' << tbl.length_cm[i] << '\n';
        }
        out.flush();
        detail::xt_calib::require_xt(bool(out), "cannot write " + fpath.string());
        out.close();
        detail::xt_calib::require_xt(!out.fail(), "cannot close " + fpath.string());
    }

    std::vector<std::string> committed;
    committed.reserve(4);
    for (std::size_t p = 0; p < 4; ++p) {
        try {
            staged[p]->commit();
            committed.emplace_back(kNames[p]);
        } catch (const std::exception& e) {
            std::string done;
            for (std::size_t i = 0; i < committed.size(); ++i) {
                if (i) done += ", ";
                done += committed[i];
            }
            if (done.empty()) done = "none";
            throw std::runtime_error(
                std::string("X-t calibration error: failed committing ") + kNames[p] +
                ".dat (already committed planes: " + done + "): " + e.what());
        }
    }
}

GR_DETAIL_DEF XtActivationCheck evaluate_xt_activation_safety(const XtCalibrationResult& res) {
    XtActivationCheck chk{};
    const auto& base = res.baseline_holdout;
    const auto& cand = res.candidate_holdout;

    if (!base.unique_reference_events || !cand.unique_reference_events) {
        chk.reasons.emplace_back("track efficiency unavailable (no unique reference events)");
    }
    if (base.peak_entries < 2 || cand.peak_entries < 2) {
        chk.reasons.emplace_back("peak RMS unavailable in common baseline window");
    }
    if (base.evaluated_events > 0) {
        if (cand.track_efficiency + 1e-6 < base.track_efficiency) {
            std::ostringstream msg;
            msg << std::fixed << std::setprecision(2)
                << "candidate track_efficiency (" << (100.0 * cand.track_efficiency)
                << "%) is lower than baseline (" << (100.0 * base.track_efficiency) << "%)";
            chk.reasons.push_back(msg.str());
        }
        if (base.focal_x_peak_rms_mm > 0.0 &&
            cand.focal_x_peak_rms_mm > base.focal_x_peak_rms_mm + 1e-6) {
            std::ostringstream msg;
            msg << std::fixed << std::setprecision(4)
                << "candidate focal_x_peak_rms_mm (" << cand.focal_x_peak_rms_mm
                << " mm) is worse (larger) than baseline (" << base.focal_x_peak_rms_mm << " mm)";
            chk.reasons.push_back(msg.str());
        }
    }

    std::vector<std::string> warn_planes;
    for (const auto& d : res.plane_diagnostics) {
        if (d.illumination_warning) {
            std::ostringstream ps;
            ps << d.plane_name << "(CV=" << std::fixed << std::setprecision(2)
               << d.wire_occupancy_cv << ">" << d.cv_threshold << ")";
            warn_planes.push_back(ps.str());
        }
    }
    if (!warn_planes.empty()) {
        std::ostringstream msg;
        msg << "non-uniform wire illumination warning on ";
        for (std::size_t i = 0; i < warn_planes.size(); ++i) {
            if (i) msg << ", ";
            msg << warn_planes[i];
        }
        chk.reasons.push_back(msg.str());
    }

    chk.safe = chk.reasons.empty();
    return chk;
}

GR_DETAIL_DEF std::string format_xt_comparison_table(const XtCalibrationResult& res) {
    const auto& base = res.baseline_holdout;
    const auto& cand = res.candidate_holdout;
    std::ostringstream os;
    os << "[gr-decode xt] Holdout Evaluation (events=" << cand.evaluated_events
       << ", method=" << xt_method_name(res.config.method)
       << ", polarity=" << drift_polarity_name(res.config.polarity) << ")\n";
    os << "  Metric                       Baseline     Candidate         Delta   Judgment\n";
    os << "  ----------------------------------------------------------------------------\n";

    auto fmt_row = [&](const char* label, double b, double c, const char* unit, bool lower_is_better) {
        const double diff = c - b;
        const bool improved = lower_is_better ? (diff <= 1e-6) : (diff >= -1e-6);
        os << "  " << std::left << std::setw(25) << label
           << std::right << std::fixed << std::setprecision(4)
           << std::setw(11) << b << ' '
           << std::setw(12) << c << ' '
           << std::showpos << std::setw(12) << diff << std::noshowpos << ' '
           << std::left << std::setw(3) << unit
           << (improved ? "  [OK]" : "  [DEGRADED]") << '\n';
    };

    if (base.unique_reference_events && cand.unique_reference_events) {
        fmt_row("track_efficiency [%]", 100.0 * base.track_efficiency, 100.0 * cand.track_efficiency, "%", false);
    } else {
        os << "  track_efficiency [%]      unavailable\n";
    }
    if (base.peak_entries >= 2 && cand.peak_entries >= 2) {
        fmt_row("focal_x_peak_rms [mm]", base.focal_x_peak_rms_mm, cand.focal_x_peak_rms_mm, "mm", true);
    } else {
        os << "  focal_x_peak_rms [mm]     unavailable\n";
    }
    os << "  Reference events with tracks: " << base.tracked_reference_events << "/" << base.unique_reference_events
       << " -> " << cand.tracked_reference_events << "/" << cand.unique_reference_events
       << ", common peak window entries: " << base.peak_entries << " -> " << cand.peak_entries << '\n';
    static constexpr const char* kPlLabels[4] = {
        "cluster_rms x1 [mm]", "cluster_rms u1 [mm]", "cluster_rms x2 [mm]", "cluster_rms u2 [mm]"};
    for (std::size_t p = 0; p < 4; ++p) {
        fmt_row(kPlLabels[p], base.plane_cluster_rms_mm[p], cand.plane_cluster_rms_mm[p], "mm", true);
    }

    os << "  Illumination uniformity (CV threshold <= " << std::fixed << std::setprecision(2)
       << res.config.illumination_cv_threshold << "):";
    for (const auto& d : res.plane_diagnostics) {
        os << ' ' << d.plane_name << '=' << std::setprecision(2) << d.wire_occupancy_cv
           << (d.illumination_warning ? "[WARN]" : "[OK]");
    }
    os << '\n';
    return os.str();
}

} // namespace gr
