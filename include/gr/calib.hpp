#pragma once

#include "event.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace gr {

namespace signal_cat {
inline constexpr std::uint16_t kPlasticStraight = 21;
inline constexpr std::uint16_t kPlasticAttenuated = 22;
inline constexpr std::uint16_t kVdc = 51;
inline constexpr std::uint16_t kRf = 401;
} // namespace signal_cat

inline constexpr const char* signal_category_name(std::uint16_t cat) noexcept {
    switch (cat) {
    case signal_cat::kPlasticStraight: return "pla_str";
    case signal_cat::kPlasticAttenuated: return "pla_att";
    case signal_cat::kVdc: return "vdc";
    case signal_cat::kRf: return "rf";
    default: return "unknown";
    }
}

enum class SignalGroup : int {
    PlasticStraight = 0,
    PlasticAttenuated = 1,
    VdcChamber = 2,
    Rf = 3,
    Count = 4
};

inline constexpr std::uint16_t group_category(SignalGroup g) noexcept {
    switch (g) {
    case SignalGroup::PlasticStraight: return signal_cat::kPlasticStraight;
    case SignalGroup::PlasticAttenuated: return signal_cat::kPlasticAttenuated;
    case SignalGroup::VdcChamber: return signal_cat::kVdc;
    case SignalGroup::Rf: return signal_cat::kRf;
    case SignalGroup::Count: break;
    }
    return 0;
}

struct ChannelMapEntry {
    int group{-1};
    int logical_id{-1};
};

// Linear time/ToT calibration (stored as float coefficients matching historical ch2ns precision).
struct AffineCalib {
    float intercept{0.0f};
    float slope{1.0f};
    double apply(double raw) const noexcept {
        return static_cast<double>(intercept) + static_cast<double>(slope) * raw;
    }
};

struct DriftTable {
    std::vector<double> time_ns;
    std::vector<double> length_cm; // stored in cm in .dat tables (multiplied by 10.0 for mm)
    double inv_step{0.0};

    void index_grid() noexcept {
        inv_step = 0.0;
        if (time_ns.size() < 2) return;
        const double step = (time_ns.back() - time_ns.front()) / static_cast<double>(time_ns.size() - 1);
        if (!(step > 0.0) || !std::isfinite(1.0 / step)) return;
        for (std::size_t i = 1; i < time_ns.size(); ++i) {
            if (std::abs(time_ns[i] - time_ns[i - 1] - step) > step * 1e-6) return;
        }
        inv_step = 1.0 / step;
    }

    // Use interpolation only as a hint. Confirm the exact upper_bound interval,
    // including after a user changes a table through the public API.
    std::size_t upper_index(double t) const noexcept {
        const auto n = time_ns.size();
        if (inv_step > 0.0 && n > 1) {
            const double estimate = (t - time_ns.front()) * inv_step;
            if (estimate >= 0.0 && estimate < static_cast<double>(n)) {
                auto i = std::min(n - 1, static_cast<std::size_t>(estimate) + 1);
                if (i > 1 && time_ns[i - 1] > t) --i;
                if (i + 1 < n && time_ns[i] <= t) ++i;
                if (time_ns[i - 1] <= t && t < time_ns[i]) return i;
            }
        }
        return static_cast<std::size_t>(
            std::upper_bound(time_ns.begin(), time_ns.end(), t) - time_ns.begin());
    }
};

struct PlaneGeometry {
    std::string name{};
    int nwire{0};
    double center_wire{0.0}; // 0-based wire center (yaml_center - 1.0)
    double pitch_mm{0.0};
    double offset_mm{0.0};
    double z_mm{0.0};
    double cos_angle{0.0};
    double sin_angle{0.0};
};

struct GrGeometry {
    bool valid{false};
    std::array<PlaneGeometry, 4> planes{};
    std::array<std::array<double, 4>, 4> inv_matrix{}; // 4x4 Gauss-Jordan inverse H^-1
    double beam_tilt_deg{45.0};
    double cached_beam_tilt_deg{std::numeric_limits<double>::quiet_NaN()};
    double beam_tilt_sin{0.0};
    double beam_tilt_cos{1.0};
};

struct FemExpectation {
    std::uint32_t fem_id{0};
    std::uint16_t fem_type{0};
};

struct KinematicsConfig {
    // Signed non-zero dispersion along GR focal-plane x-axis [mm / %].
    // Default 218.51 = 154.51 * sqrt(2). Negative values are valid (e.g. flipped angle).
    double focal_dispersion_mm_per_pct{218.51};
    double central_momentum_mev_c{0.0};
    double particle_mass_mev{0.0};
};

struct RunRange {
    std::uint64_t first{0};
    std::uint64_t last{0};
};

// Optional calibration filename overrides (empty = standardized names with legacy fallback).
struct CalibFileNames {
    std::string map{};          // relative to calib_dir, default: "gr.map"
    std::string vdc_tcal{};     // default: "vdc_tcal.dat" (fallback: "vdc_gr_str.ch2ns.dat")
    std::string pla_str_tcal{}; // default: "pla_str_tcal.dat" (fallback: "pla_gr_str_ch2ns.dat")
    std::string pla_att_tcal{}; // default: "pla_att_tcal.dat" (fallback: "pla_gr_att_ch2ns.dat")
    std::string rf_tcal{};      // default: "rf_tcal.dat" (fallback: "ch2ns.dat")
};

namespace detail::calib {
// GR plane sizes are fixed. The user supplies the first logical ID of each plane.
inline constexpr std::array<int, 4> kWireCounts{{192, 208, 192, 208}};

inline bool valid_vdc_offsets(const std::array<int, 4>& starts) noexcept {
    for (std::size_t i = 0; i < starts.size(); ++i) {
        const int limit = i + 1 < starts.size() ? starts[i + 1] : 800;
        if (starts[i] < 0 || starts[i] >= 800 || starts[i] + kWireCounts[i] != limit) return false;
    }
    return true;
}
} // namespace detail::calib

struct DetectorCalib {
    // Keys are stable roles, not absolute paths. Overrides replace their original digest.
    std::map<std::string, std::string> file_sha256;
    std::string calib_id{"gr-default"};
    std::optional<std::uint64_t> expected_run{};
    bool allow_any_run{true};
    std::vector<RunRange> applicable_runs{};
    std::vector<FemExpectation> expected_fems;
    std::optional<FullHardwareTrigger> full_hw_trigger{};

    // Trigger & slicer window parameters (in 4-ns common clock ticks)
    int slicer_before_ticks{125};
    int slicer_after_ticks{125};

    // Reference plastic & VDC gate parameters
    int pl_ref_left_id{2};
    int pl_ref_right_id{3};
    double pl_coincidence_ns{50.0};
    double vdc_dt_min_ns{-250.0};
    double vdc_dt_max_ns{50.0};
    std::size_t vdc_dt_nbins{1500};

    // Optional timing offset applied to VDC hits when exporting to Tamii BLD1 (.bld) [ns].
    double bld_vdc_offset_ns{0.0};

    // Required [detector] vdc_id_offsets in X1, U1, X2, U2 order. No implicit mapping.
    std::array<int, 4> plane_wire_starts{{-1, -1, -1, -1}};

    bool rf_enabled{true};
    bool hbf_order{false};
    bool full_hbf{false};

    // Lookup tables: indexed by expected_fems slot [0..N-1][0..255], plus O(1) 16-bit GEO LUT
    std::vector<std::array<ChannelMapEntry, 256>> fem_channels;
    std::map<std::uint32_t, std::size_t> fem_id_to_slot;
    std::map<std::uint32_t, std::size_t> geo_to_slot;
    std::vector<std::int16_t> geo_to_slot_lut; // size 65536 when built (-1 = unmapped, -2 = fallback)
    std::array<int, 4> max_logical_id_by_group{{-1, -1, -1, -1}};

    std::array<std::vector<AffineCalib>, 4> affine_calib;
    std::array<DriftTable, 4> drift_tables;
    std::array<std::filesystem::path, 4> drift_table_paths{};
    GrGeometry geometry{};
    KinematicsConfig kinematics{};

    // Load GR calibration directory (maps, time calibration tables, x1..u2.dat, geometry.yaml, plane.yaml).
    static DetectorCalib load_dir(
        const std::filesystem::path& calib_dir,
        std::optional<std::uint64_t> expected_run_override = std::nullopt,
        const std::vector<FemExpectation>& custom_fems = {},
        const CalibFileNames& file_names = {},
        bool rf_enabled = true);

    void rebuild_lookup_tables() {
        geo_to_slot_lut.assign(65536u, -1);
        for (const auto& kv : geo_to_slot) {
            if (kv.first < 65536u && kv.second < 32767u) {
                geo_to_slot_lut[kv.first] = static_cast<std::int16_t>(kv.second);
            }
        }
        for (const auto& kv : fem_id_to_slot) {
            const std::uint32_t g = kv.first & 0xffffu;
            if (kv.second >= 32767u) {
                geo_to_slot_lut[g] = -2;
                continue;
            }
            const auto s = static_cast<std::int16_t>(kv.second);
            if (geo_to_slot_lut[g] == -1) {
                geo_to_slot_lut[g] = s;
            } else if (geo_to_slot_lut[g] != s) {
                geo_to_slot_lut[g] = -2;
            }
        }
    }

    bool is_run_applicable(std::uint64_t run_num) const noexcept {
        if (allow_any_run) return true;
        for (const auto& rr : applicable_runs) {
            if (run_num >= rr.first && run_num <= rr.last) return true;
        }
        return false;
    }

    std::string applicable_runs_string() const;

    int lookup_fem_slot(std::uint32_t fem_id) const noexcept {
        if (geo_to_slot_lut.size() == 65536u) {
            const std::int16_t s = geo_to_slot_lut[fem_id & 0xffffu];
            if (s >= -1) return static_cast<int>(s);
        }
        const auto it = fem_id_to_slot.find(fem_id);
        if (it != fem_id_to_slot.end()) return static_cast<int>(it->second);
        const auto git = geo_to_slot.find(fem_id & 0xffffu);
        if (git != geo_to_slot.end()) return static_cast<int>(git->second);
        return -1;
    }

    int lookup_exact_fem_slot(std::uint32_t fem_id) const noexcept {
        if (geo_to_slot_lut.size() == 65536u) {
            const std::int16_t s = geo_to_slot_lut[fem_id & 0xffffu];
            if (s >= 0 && static_cast<std::size_t>(s) < expected_fems.size() &&
                expected_fems[static_cast<std::size_t>(s)].fem_id == fem_id) {
                return static_cast<int>(s);
            }
            if (s >= -1) return -1;
        }
        const auto it = fem_id_to_slot.find(fem_id);
        return (it != fem_id_to_slot.end()) ? static_cast<int>(it->second) : -1;
    }

    const ChannelMapEntry* lookup_channel(std::uint32_t fem_id, std::uint16_t channel) const noexcept {
        if (channel >= 256u) return nullptr;
        const int slot = lookup_exact_fem_slot(fem_id);
        if (slot < 0 || static_cast<std::size_t>(slot) >= fem_channels.size()) return nullptr;
        const auto& entry = fem_channels[static_cast<std::size_t>(slot)][channel];
        return entry.group >= 0 ? &entry : nullptr;
    }
};

// Histogram suite configuration for unified `.root` (`[hist]` section in calib.conf).
// Every axis uses `<min>:<max>[/<nbins>]` and carries a sensible default when omitted.
struct HistConfig {
    bool enabled{true};
    HistAxis focal_x_mm{-600.0, 600.0, 1200};
    HistAxis focal_x_2d_mm{-600.0, 600.0, 240};
    HistAxis focal_y_mm{-40.0, 40.0, 160};
    HistAxis focal_thx_deg{-10.0, 10.0, 200};
    HistAxis focal_thy_deg{-5.0, 5.0, 100};
    HistAxis vdc_raw_t_ns{0.0, 524288.0, 200};
    std::optional<HistAxis> vdc_dt_2d_ns{}; // default: [detector.vdc_dt_min_ns, detector.vdc_dt_max_ns] / 200
    HistAxis vdc_q{0.0, 200.0, 200};
    HistAxis pla_str_q{0.0, 1000.0, 200};
    HistAxis pla_att_q{0.0, 400.0, 200};
    HistAxis pla_tdiff_ns{-50.0, 50.0, 200};
    HistAxis pla_qdiff{-200.0, 200.0, 200};
    HistAxis rf_t_ns{-1000.0, 1000.0, 200};
};

// Optional in-memory payload pruning on completed micro-batches.
struct OutputPruneOptions {
    bool prune_raw_hits{false};
    bool prune_signals{false};
    bool prune_plane_hits{false};
    bool prune_clusters{false};
};

struct PipelineOptions {
    bool allow_run_mismatch{false}; // Reject runs outside DetectorCalib::applicable_runs unless explicitly true

    // Stage enable flags (used for partial-stage operations such as X-t calibration or custom pipelines)
    bool enable_mapping{true};
    bool enable_time_calibration{true};
    bool enable_drift_calibration{true};
    bool enable_clustering{true};
    bool enable_tracking{true};
    bool enable_spectrum{true};

    // Output detail & payload pruning
    SaveDetail save_detail{SaveDetail::Summary};
    OutputPruneOptions prune{};

    // Clustering & tracking parameters
    double cluster_time_window_ns{200.0};
    std::size_t cluster_min_hits{2};
    std::size_t cluster_max_hits{6};
    std::size_t cluster_min_wires{3};
    double cluster_pitch_factor{-0.6};
    double track_seed_window_ns{10.0};
    double track_max_ssr{10.0};
    bool require_complete_window_for_tracks{false};

    // Unified focal-plane `focal_x` spectrum gates and dispersion scale:
    //   thx_min_deg / thx_max_deg: horizontal angle [deg]
    //   y_proj_z_mm / y_min_mm / y_max_mm: vertical projection Y + Z * b_slope [mm]
    double thx_min_deg{-45.0};
    double thx_max_deg{45.0};
    double y_proj_z_mm{0.0};
    double y_min_mm{-1000.0};
    double y_max_mm{1000.0};
    double kev_per_mm{34.6};

    // Histogram suite & axis settings (`[hist]` section in calib.conf)
    HistConfig hist{};
};

struct CalibConfig {
    DetectorCalib calib{};
    PipelineOptions pipeline_opts{};
};

enum class CalibSource : std::uint8_t {
    None = 0,
    Cli = 1,
    Env = 2,
    Cwd = 3,
    UserConfig = 4,
    Bundled = 5,
};

inline constexpr const char* calib_source_name(CalibSource s) noexcept {
    switch (s) {
    case CalibSource::None: return "none";
    case CalibSource::Cli: return "cli";
    case CalibSource::Env: return "env";
    case CalibSource::Cwd: return "cwd";
    case CalibSource::UserConfig: return "user_config";
    case CalibSource::Bundled: return "bundled";
    }
    return "none";
}

struct ResolvedCalibPath {
    std::filesystem::path path{};
    CalibSource source{CalibSource::None};
};

GrGeometry build_gr_geometry_from_yaml(const std::filesystem::path& geometry_yaml,
                                       const std::filesystem::path& plane_yaml);

// Verify internal stage ordering dependencies before running a pipeline session.
void validate_pipeline_dependencies(const PipelineOptions& opts);

// Load a calibration directory (maps + tables + calib.conf)
// or a standalone 3-section calib.conf file ([detector], [analysis], and optional [hist]).
CalibConfig load_calib(const std::filesystem::path& calib_path);

// Replace the 4 VDC drift tables (`x1.dat`, `u1.dat`, `x2.dat`, `u2.dat`) from `xt_dir`.
DetectorCalib apply_xt_dir_to_calib(const DetectorCalib& base, const std::filesystem::path& xt_dir);

// User-level default calibration configuration path ($XDG_CONFIG_HOME/gr-decode/calib or ~/.config/gr-decode/calib).
std::filesystem::path user_calib_config_file();
std::optional<std::filesystem::path> read_user_default_calib();

// Resolve calibration path using priority: cli_path -> $GR_CALIB -> ./calib.conf -> user_calib_config_file().
ResolvedCalibPath resolve_calib_path(const std::filesystem::path& cli_path = {});

} // namespace gr
