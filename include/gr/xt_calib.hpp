#pragma once

#include "calib.hpp"
#include "event.hpp"
#include "pipeline.hpp"
#include "span.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace gr {

enum class XtMethod : std::uint8_t {
    Integral = 0,          // Cumulative drift-time histogram integral
    SmoothedIntegral = 1,  // Outlier-clipped + 3-point Hann smoothed cumulative integral
    ResidualIterative = 2, // Integral + 4-plane cluster linear-fit residual correction
};

enum class DriftPolarity : std::uint8_t {
    IncreasingWithDt = 0,  // Larger dt -> larger drift distance (0 -> max_drift_mm) [GR default]
    DecreasingWithDt = 1,  // Larger dt -> smaller drift distance (max_drift_mm -> 0) [reverse common-stop TDC]
};

const char* xt_method_name(XtMethod m) noexcept;
const char* drift_polarity_name(DriftPolarity p) noexcept;

struct XtGenConfig {
    XtMethod method{XtMethod::Integral};
    DriftPolarity polarity{DriftPolarity::IncreasingWithDt};
    double t_min_ns{-249.9};
    double bin_width_ns{0.2};
    std::size_t num_bins{1500}; // [-249.9, +50.1] ns -> upper edges -249.7 .. +50.1
    std::size_t min_hits_per_plane{1000};
    bool require_unique_reference{true};
    bool allow_run_mismatch{false};
    double illumination_cv_threshold{1.2}; // Warn if wire occupancy CV > threshold
    std::array<double, 4> max_drift_mm{{10.0, 10.0, 10.0, 10.0}}; // Per-plane max drift distance [mm]
    std::optional<PipelineOptions> eval_pipeline_opts{}; // Optional [analysis] cuts for holdout evaluation
};

struct PlaneXtDiagnostics {
    std::string plane_name{};
    double max_drift_mm{10.0};
    std::uint64_t in_gate_hits{0};
    std::uint64_t underflow_hits{0};
    std::uint64_t overflow_hits{0};
    double wire_occupancy_cv{0.0};
    double cv_threshold{1.2};
    bool illumination_warning{false};
};

struct XtHoldoutMetrics {
    std::uint64_t evaluated_events{0};
    std::array<double, 4> plane_cluster_rms_mm{};
    std::uint64_t reconstructed_track_count{0};
    std::uint64_t tracked_reference_events{0};
    std::uint64_t unique_reference_events{0};
    double track_efficiency{0.0};
    std::size_t peak_bin{0};
    std::uint64_t peak_entries{0};
    double focal_x_peak_rms_mm{0.0};
};

struct XtCalibrationResult {
    XtGenConfig config{};
    std::uint64_t source_run{0};
    std::vector<std::uint64_t> source_runs{};
    std::array<DriftTable, 4> tables{};
    std::array<std::vector<std::uint64_t>, 4> raw_histograms{};
    std::array<PlaneXtDiagnostics, 4> plane_diagnostics{};
    XtHoldoutMetrics baseline_holdout{};
    XtHoldoutMetrics candidate_holdout{};
};

// In-memory generation & holdout evaluation (for unit tests and pre-loaded batches).
XtCalibrationResult generate_and_evaluate_xt(const EventBatch& fit_events,
                                             const EventBatch& holdout_events,
                                             const DetectorCalib& baseline_calib,
                                             const XtGenConfig& cfg = {});

// O(1)-RAM streaming X-t generation & 80/20 holdout evaluation across one or more .grd / .dat / .grraw runs.
XtCalibrationResult generate_and_evaluate_xt_streaming(Span<const std::filesystem::path> input_paths,
                                                       const DetectorCalib& baseline_calib,
                                                       const XtGenConfig& cfg = {},
                                                       std::size_t micro_batch_events = 2048);

XtCalibrationResult generate_and_evaluate_xt_streaming(const std::filesystem::path& input_path,
                                                       const DetectorCalib& baseline_calib,
                                                       const XtGenConfig& cfg = {},
                                                       std::size_t micro_batch_events = 2048);

// Atomically write ONLY the four X-t drift tables (`x1.dat`, `u1.dat`, `x2.dat`, `u2.dat`) to `out_dir`.
void save_xt_tables(const XtCalibrationResult& result,
                    const std::filesystem::path& out_dir,
                    bool allow_overwrite = false,
                    Span<const std::filesystem::path> protected_paths = {});

struct XtActivationCheck {
    bool safe{true};
    std::vector<std::string> reasons;
};

XtActivationCheck evaluate_xt_activation_safety(const XtCalibrationResult& res);

std::string format_xt_comparison_table(const XtCalibrationResult& res);

} // namespace gr
