#pragma once

#include "calib.hpp"
#include "event.hpp"
#include "event_builder.hpp"
#include "storage.hpp"

#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <optional>
#include <string>

namespace gr {

struct RootWriteOptions {
    SaveDetail detail{SaveDetail::Summary};
    bool allow_overwrite{false};
    std::filesystem::path source_input_path{};
    PipelineOptions pipeline_opts{};
};

// Stateful streaming writer for the unified `gr-decode` `.root` format (schema 2.0, Zstd level 1).
// Writes TTree("tree"), TH1D("focal_x"), optional hist/ directory, and TObjString("gr_meta").
class RootOutputWriter {
public:
    RootOutputWriter(const std::filesystem::path& output_root_path,
                     const DetectorCalib& calib,
                     RootWriteOptions opts = {});
    ~RootOutputWriter();

    RootOutputWriter(const RootOutputWriter&) = delete;
    RootOutputWriter& operator=(const RootOutputWriter&) = delete;

    void write_batch(const EventBatch& micro_batch);

    void finalize(const RunProvenance& provenance,
                  const TriggerAssociationSummary& trigger_summary,
                  const FocalSpectrum1D& focal_x_spectrum,
                  const ContainerMetadata& input_container = {});

private:
    struct Impl;
    Impl* impl_{nullptr};
};

// Convenience single-batch wrapper.
void write_root_output(const EventBatch& batch,
                       const DetectorCalib& calib,
                       const TriggerAssociationSummary& trigger_summary,
                       const std::filesystem::path& output_root_path,
                       RootWriteOptions opts = {});

struct RootInspectSummary {
    std::string file{};
    std::uint64_t bytes{0};
    std::uint64_t run{0};
    std::string schema_version{};
    bool has_tree{false};
    bool has_focal_x_hist{false};
    bool has_hist_dir{false};
    bool has_gr_meta{false};
    std::uint64_t entries{0};
    bool input_salvaged{false};
    bool input_incomplete{false};
    std::string save_detail{};
    std::string salvage_reason{};
    bool has_tracks_branch{false};
    bool has_raw_hits_branch{false};
    bool has_signals_branch{false};
    bool has_plane_hits_branch{false};
    bool has_clusters_branch{false};
    bool has_kinematics_branch{false};
    std::string meta_json{};
};

RootInspectSummary inspect_root_file(const std::filesystem::path& root_path);

// Options for `gr-decode eval` focal-plane position/energy resolution & angular aberration evaluation.
// Supports unified `.root`, `.grd`, `.dat`, and `.grraw` inputs. All angles are in degrees [deg].
struct EvalOptions {
    std::filesystem::path input_path{};
    std::optional<DetectorCalib> direct_calib{};
    std::optional<PipelineOptions> calib_defaults{};
    std::optional<double> thx_min_deg{};
    std::optional<double> thx_max_deg{};
    std::optional<double> y_proj_z_mm{};
    std::optional<double> y_min_mm{};
    std::optional<double> y_max_mm{};
    std::optional<double> x_min_mm{};
    std::optional<double> x_max_mm{};
    std::optional<double> kev_per_mm{};
    double c1{0.0};                  // 1st-order aberration [mm / deg]
    double c2{0.0};                  // 2nd-order aberration [mm / deg^2]
    bool holdout{false};             // Reserve every fifth event for evaluation
    bool auto_corr{false};           // Auto-fit optimal (c1, c2) around peak
    bool allow_overwrite{false};     // Allow overwriting existing out_plot (-f / --force)
    std::filesystem::path out_plot{};
    std::filesystem::path log_file{};
};

struct EvalResult {
    std::uint64_t run{0};
    std::string source_kind{};
    std::uint64_t total_events{0};
    std::size_t total_good_tracks{0};
    std::int64_t gated_entries{0};
    double thx_min_deg{-45.0};
    double thx_max_deg{45.0};
    double y_proj_z_mm{0.0};
    double y_min_mm{-1000.0};
    double y_max_mm{1000.0};
    double x_min_mm{-600.0};
    double x_max_mm{600.0};
    double kev_per_mm{34.6};
    double c1{0.0};
    double c2{0.0};
    double peak_x_mm{0.0};
    double sigma_mm{0.0};
    double fwhm_mm{0.0};
    double fwhm_kev{0.0};
    double fwhm_error_kev{0.0};
    std::string fit_method{};
    int fit_status{-1};
    std::uint64_t fit_entries{0};
};

EvalResult evaluate_resolution(const EvalOptions& opts, std::ostream& report_out);

} // namespace gr
