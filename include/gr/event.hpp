#pragma once

#include "span.hpp"
#include "version.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace gr {

struct DetectorCalib;

inline constexpr std::uint32_t kEventSchemaMajor = 2;
inline constexpr std::uint32_t kEventSchemaMinor = 0;
inline constexpr const char* kEventSchemaVersion = kSchemaVersion;
inline constexpr std::uint32_t kAbsentU32 = 0xffffffffu;

namespace detail_math {
inline constexpr double kPi = 3.141592653589793238462643383279502884;
inline constexpr double kRadToDeg = 180.0 / kPi;
inline constexpr double kDegToRad = kPi / 180.0;
} // namespace detail_math

namespace window_flag {
inline constexpr std::uint8_t kNone = 0;
inline constexpr std::uint8_t kBeforeHbf = 1u << 0;
inline constexpr std::uint8_t kAfterHbf = 1u << 1;
inline constexpr std::uint8_t kEarlierBeforeHbf = 1u << 2;
} // namespace window_flag

namespace event_status {
inline constexpr std::uint32_t kOk = 0;
inline constexpr std::uint32_t kEmptyObservation = 1u << 0;
inline constexpr std::uint32_t kMissingFem = 1u << 1;
inline constexpr std::uint32_t kTriggerUnmatched = 1u << 2;
inline constexpr std::uint32_t kWindowBoundaryCrossed = 1u << 3;
inline constexpr std::uint32_t kFlaggedTimeFrame = 1u << 4;
inline constexpr std::uint32_t kNoReferenceTime = 1u << 5;
inline constexpr std::uint32_t kMultipleReferenceTimes = 1u << 6;
inline constexpr std::uint32_t kOutOfRangeDrift = 1u << 8;
inline constexpr std::uint32_t kAmbiguousTrackSeed = 1u << 9;
inline constexpr std::uint32_t kUnknownFem = 1u << 10;
inline constexpr std::uint32_t kDuplicateFem = 1u << 11;
inline constexpr std::uint32_t kMissingAdjacentFem = 1u << 12;
inline constexpr std::uint32_t kOutOfBoundsTrack = 1u << 13;
} // namespace event_status

enum class TriggerMatchStatus : std::uint8_t {
    Matched = 0,
    FullWindow = 1,
    UnverifiedStandalone = 2,
    MissingMeta = 3,
    UnexpectedSlicerLayout = 4,
    FlaggedTimeFrame = 5,
    GroupCountMismatch = 6,
    HeartbeatUnknown = 7,
    GroupIdMismatch = 8,
    FemSetMismatch = 9,
    CopiedDelimiterMismatch = 10,
    TriggerOutsideHeartbeat = 11,
    HitOutsideTriggerWindow = 12,
};

inline constexpr std::size_t kTriggerStatusCount = 13;

inline const char* trigger_status_name(TriggerMatchStatus s) noexcept {
    switch (s) {
    case TriggerMatchStatus::Matched: return "matched";
    case TriggerMatchStatus::FullWindow: return "full_window";
    case TriggerMatchStatus::UnverifiedStandalone: return "unverified_standalone";
    case TriggerMatchStatus::MissingMeta: return "missing_meta";
    case TriggerMatchStatus::UnexpectedSlicerLayout: return "unexpected_slicer_layout";
    case TriggerMatchStatus::FlaggedTimeFrame: return "flagged_timeframe";
    case TriggerMatchStatus::GroupCountMismatch: return "group_count_mismatch";
    case TriggerMatchStatus::HeartbeatUnknown: return "heartbeat_unknown";
    case TriggerMatchStatus::GroupIdMismatch: return "group_id_mismatch";
    case TriggerMatchStatus::FemSetMismatch: return "fem_set_mismatch";
    case TriggerMatchStatus::CopiedDelimiterMismatch: return "copied_delimiter_mismatch";
    case TriggerMatchStatus::TriggerOutsideHeartbeat: return "trigger_outside_heartbeat";
    case TriggerMatchStatus::HitOutsideTriggerWindow: return "hit_outside_trigger_window";
    }
    return "unknown";
}

inline bool parse_trigger_status_name(const std::string& name, TriggerMatchStatus& out) noexcept {
    for (std::size_t i = 0; i < kTriggerStatusCount; ++i) {
        const auto s = static_cast<TriggerMatchStatus>(i);
        if (name == trigger_status_name(s)) {
            out = s;
            return true;
        }
    }
    return false;
}

// Output branch detail level for unified `.root` files:
//   Summary: fixed-length scalar and small fixed-array columns only (default)
//   Tracks:  Summary plus variable-length all-track arrays
//   Full:    Tracks plus board state, VDC hits, clusters, members, raw hits, and signals
enum class SaveDetail : std::uint8_t {
    Summary = 0,
    Tracks = 1,
    Full = 2,
};

inline constexpr const char* save_detail_name(SaveDetail d) noexcept {
    switch (d) {
    case SaveDetail::Summary: return "summary";
    case SaveDetail::Tracks: return "tracks";
    case SaveDetail::Full: return "full";
    }
    return "summary";
}

inline SaveDetail parse_save_detail(const std::string& s) {
    if (s == "summary") return SaveDetail::Summary;
    if (s == "tracks") return SaveDetail::Tracks;
    if (s == "full") return SaveDetail::Full;
    throw std::invalid_argument("invalid save_detail '" + s + "' (expected summary, tracks, or full)");
}

struct FullHardwareTrigger {
    std::uint32_t fem_id{0};
    std::uint16_t channel{0};
};

// Acquisition provenance metadata for AMANEQ-origin streams (.dat / .grraw / .grd).
struct AcquisitionMetadata {
    bool known{false};
    bool tap{false};
    bool sampled{false};
    bool sequenced{false};
    bool hbf_order{false};
    bool full_hbf{false};
    std::uint64_t gaps{0};
    std::optional<std::uint32_t> selected_hbf{};
    std::uint32_t before{0};
    std::uint32_t after{0};
    std::optional<FullHardwareTrigger> trigger{};

    bool differs_from(const DetectorCalib& c) const noexcept;
    std::string json() const;
};

struct RawHit {
    std::uint32_t fem_id{0};
    std::uint16_t fem_type{0};
    std::uint16_t channel{0};
    std::uint8_t word_tag{0};
    bool has_tot{false};
    std::int16_t hb_epoch_offset{0};
    std::uint32_t raw_tdc{0};
    std::uint32_t raw_tot{0};
    std::uint32_t raw_order{0};
};

struct CalibratedSignal {
    std::uint16_t category{0};
    std::int16_t detector_id{0};
    double time_ns{0.0};
    double tot_ns{0.0};
    std::uint32_t raw_hit_offset{0};
};

namespace plane_hit_flag {
inline constexpr std::uint8_t kNone = 0;
inline constexpr std::uint8_t kOutOfXtRange = 1u << 0;
} // namespace plane_hit_flag

struct PlaneHit {
    std::uint8_t plane{0};           // 0:x1, 1:u1, 2:x2, 3:u2
    std::uint8_t flags{0};           // bitmask of plane_hit_flag::*
    std::int16_t wire{0};            // 0-based wire index (X1/X2: 0..191, U1/U2: 0..207)
    double dt_ns{0.0};
    double tot_ns{0.0};
    double drift_mm{std::numeric_limits<double>::quiet_NaN()};
    double reference_ns{0.0};
    std::uint32_t signal_offset{0};  // Batch-level index into EventBatch::signals
    std::uint32_t event_hit_index{0}; // Before sorting, within the event
};

struct Cluster {
    std::uint8_t plane{0};
    double pos_wire{0.0};            // 0-based wire position
    double angle{0.0};               // cluster_pitch_factor / best_slope (Artemis HitAngle ratio, not deg)
    double reference_ns{0.0};
    // Batch-level half-open slice [member_begin, member_end) into EventBatch::cluster_members.
    std::uint32_t member_begin{0};
    std::uint32_t member_end{0};
};

struct ClusterMember {
    std::int32_t cluster_index{0};   // 0-based within event
    std::int16_t wire{0};            // 0-based wire index (X1/X2: 0..191, U1/U2: 0..207)
    double dt_ns{0.0};
    double signed_drift_mm{0.0};
    std::uint32_t hit_index{0};      // Index into event_plane_hits(ev) before pruning
};

struct Track {
    double x_mm{0.0};
    double y_mm{0.0};
    double a_slope{0.0};             // dx/dz (dimensionless slope)
    double b_slope{0.0};             // dy/dz (dimensionless slope)
    double ssr{0.0};                 // Unclamped true sum of squared residuals [mm^2]
    std::int32_t track_id{-1};       // 1 if ssr < track_max_ssr, else -1
    double reference_ns{0.0};
    std::array<double, 4> cluster_pos_wire{{
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::quiet_NaN()}}; // 0-based wire position per plane
    std::array<std::uint8_t, 4> source_planes{{0, 1, 2, 3}};
    std::array<std::int32_t, 4> cluster_indices{{-1, -1, -1, -1}};
    std::uint8_t plane_mask{0};
    double delta_percent{std::numeric_limits<double>::quiet_NaN()};     // Always computed when finite x_mm
    double momentum_mev_c{std::numeric_limits<double>::quiet_NaN()};    // NaN if central_momentum_mev_c <= 0
    double kinetic_energy_mev{std::numeric_limits<double>::quiet_NaN()}; // NaN if central_momentum_mev_c <= 0

    double thx_deg() const noexcept { return std::atan(a_slope) * detail_math::kRadToDeg; }
    double thy_deg() const noexcept { return std::atan(b_slope) * detail_math::kRadToDeg; }
};

struct PlasticSummary {
    std::array<std::int32_t, 3> npair{{0, 0, 0}};
    std::array<double, 3> tot_geo_ns{{
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::quiet_NaN()}};
    std::array<double, 3> tdiff_ns{{
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::quiet_NaN()}};
    std::array<std::int32_t, 3> att_npair{{0, 0, 0}};
    std::array<double, 3> att_tot_geo_ns{{
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::quiet_NaN()}};
    std::int32_t rf_nhit{0};
    double rf_time_ns{std::numeric_limits<double>::quiet_NaN()};
};

struct ReconStats {
    std::uint64_t input_events{0};
    std::uint64_t empty_raw_events{0};
    std::uint64_t trigger_matched_events{0};
    std::uint64_t window_complete_events{0};
    std::uint64_t unique_reference_events{0};
    std::uint64_t multi_reference_events{0};
    std::uint64_t no_reference_events{0};
    std::uint64_t total_raw_hits{0};
    std::uint64_t mapped_signals{0};
    std::uint64_t gated_plane_hits{0};
    std::uint64_t out_of_range_drift_hits{0};
    std::uint64_t total_clusters{0};
    std::uint64_t reconstructed_tracks{0};
    std::uint64_t good_fit_events{0};
    std::uint64_t rejected_non_unique_plane_tracks{0};
    std::uint64_t rejected_ambiguous_seed_tracks{0};
    std::uint64_t focal_spectrum_entries{0};
};

struct HistAxis {
    double min{0.0};
    double max{1.0};
    std::size_t nbins{100};

    double bin_width() const noexcept {
        return nbins > 0 ? (max - min) / static_cast<double>(nbins) : 0.0;
    }

    int find_bin_1based(double v) const noexcept {
        if (!std::isfinite(v) || nbins == 0 || max <= min) return 0;
        if (v < min) return 0;
        if (v >= max) return static_cast<int>(nbins) + 1;
        const double pos = (v - min) / (max - min) * static_cast<double>(nbins);
        const auto idx = static_cast<std::size_t>(std::floor(pos));
        return static_cast<int>(std::min(idx, nbins - 1)) + 1;
    }
};

// Dynamic 1D focal-plane spectrum (bins[0] = underflow, bins[1..nbins] = [min, max), bins[nbins+1] = overflow).
struct FocalSpectrum1D {
    HistAxis axis{-600.0, 600.0, 1200};
    std::vector<std::int64_t> bins;

    FocalSpectrum1D() : bins(axis.nbins + 2, 0) {}
    explicit FocalSpectrum1D(HistAxis ax) : axis(ax), bins(ax.nbins + 2, 0) {}

    void reset(HistAxis ax) {
        axis = ax;
        bins.assign(ax.nbins + 2, 0);
    }

    void zero() {
        if (bins.size() != axis.nbins + 2) {
            bins.assign(axis.nbins + 2, 0);
        } else {
            std::fill(bins.begin(), bins.end(), 0);
        }
    }

    void fill(double x) {
        if (bins.size() != axis.nbins + 2) {
            bins.assign(axis.nbins + 2, 0);
        }
        bins[static_cast<std::size_t>(axis.find_bin_1based(x))] += 1;
    }

    void add_from(const FocalSpectrum1D& other) {
        if (bins.size() != other.bins.size() ||
            std::abs(axis.min - other.axis.min) > 1e-12 ||
            std::abs(axis.max - other.axis.max) > 1e-12 ||
            axis.nbins != other.axis.nbins) {
            axis = other.axis;
            bins = other.bins;
            return;
        }
        for (std::size_t i = 0; i < bins.size(); ++i) {
            bins[i] += other.bins[i];
        }
    }
};

struct ObservedBoard {
    std::uint32_t fem_id{0};
    std::uint16_t hb_flags{0};
};

struct RunProvenance {
    std::string schema_version{kEventSchemaVersion};
    std::uint64_t run{0};
    std::uint64_t start_unixtime{0};
    std::string run_comment{};
    std::string source_identifier{};
    std::string calib_id{};
    std::string software_version{kSoftwareVersion};
    bool has_unverified_wiring{false};
    bool run_mismatch_overridden{false};
    ReconStats stats{};
};

// Columnar Structure-of-Arrays (SoA) batch of reconstructed GR events.
struct EventBatch {
    RunProvenance provenance{};

    // Per-event identification & provenance
    std::vector<std::uint64_t> event_index;
    std::vector<std::uint64_t> run;
    std::vector<std::uint64_t> frame_seq;
    std::vector<std::uint64_t> file_offset;
    std::vector<std::uint32_t> tf_id;
    std::vector<std::uint16_t> tf_type;

    // Trigger & clock columns (explicit validity flags avoid confusing 0 with absent)
    std::vector<std::uint8_t> has_heartbeat;
    std::vector<std::uint32_t> hbf_id;
    std::vector<std::uint8_t> has_trigger;
    std::vector<std::uint64_t> meta_frame_seq;
    std::vector<std::uint32_t> trigger_index;
    std::vector<std::uint32_t> trigger_time_4ns;
    std::vector<std::uint32_t> trigger_raw_type;
    std::vector<std::uint8_t> trigger_window_flags;
    std::vector<TriggerMatchStatus> trigger_status;

    // Electronics & event-level quality
    std::vector<std::uint32_t> expected_fem_mask;
    std::vector<std::uint32_t> received_fem_mask;
    std::vector<std::uint32_t> status_flags;
    std::vector<std::uint32_t> reference_count;

    // Offset tables (length = num_events() + 1, initialized with {0})
    std::vector<std::size_t> board_offsets{0};
    std::vector<std::size_t> raw_hit_offsets{0};
    std::vector<std::size_t> signal_offsets{0};
    std::vector<std::size_t> plane_hit_offsets{0};
    std::vector<std::size_t> cluster_offsets{0};
    std::vector<std::size_t> member_offsets{0};
    std::vector<std::size_t> track_offsets{0};

    // Contiguous child payload arrays
    std::vector<ObservedBoard> boards;
    std::vector<RawHit> raw_hits;
    std::vector<CalibratedSignal> signals;
    std::vector<PlaneHit> plane_hits;
    std::vector<Cluster> clusters;
    std::vector<ClusterMember> cluster_members;
    std::vector<Track> tracks;

    // Focal-plane `focal_x` spectrum (dynamic axis; default [-600, 600) mm / 1200 bins)
    FocalSpectrum1D focal_x_spectrum{};

    std::size_t num_events() const noexcept { return event_index.size(); }

    void clear() {
        const auto keep_id = provenance.calib_id;
        *this = EventBatch{};
        provenance.calib_id = keep_id;
    }

    // Clear per-batch rows while retaining allocated vector capacities for O(1)-RAM streaming.
    void clear_keep_capacity() {
        event_index.clear();
        run.clear();
        frame_seq.clear();
        file_offset.clear();
        tf_id.clear();
        tf_type.clear();
        has_heartbeat.clear();
        hbf_id.clear();
        has_trigger.clear();
        meta_frame_seq.clear();
        trigger_index.clear();
        trigger_time_4ns.clear();
        trigger_raw_type.clear();
        trigger_window_flags.clear();
        trigger_status.clear();
        expected_fem_mask.clear();
        received_fem_mask.clear();
        status_flags.clear();
        reference_count.clear();

        board_offsets.assign(1, 0);
        raw_hit_offsets.assign(1, 0);
        signal_offsets.assign(1, 0);
        plane_hit_offsets.assign(1, 0);
        cluster_offsets.assign(1, 0);
        member_offsets.assign(1, 0);
        track_offsets.assign(1, 0);

        boards.clear();
        raw_hits.clear();
        signals.clear();
        plane_hits.clear();
        clusters.clear();
        cluster_members.clear();
        tracks.clear();

        provenance.stats = ReconStats{};
        focal_x_spectrum.zero();
    }

    Span<const ObservedBoard> event_boards(std::size_t ev) const {
        if (board_offsets.size() != num_events() + 1) return {};
        return Span<const ObservedBoard>(boards).subspan(
            board_offsets[ev], board_offsets[ev + 1] - board_offsets[ev]);
    }
    Span<const RawHit> event_raw_hits(std::size_t ev) const {
        return Span<const RawHit>(raw_hits).subspan(
            raw_hit_offsets[ev], raw_hit_offsets[ev + 1] - raw_hit_offsets[ev]);
    }
    Span<const CalibratedSignal> event_signals(std::size_t ev) const {
        return Span<const CalibratedSignal>(signals).subspan(
            signal_offsets[ev], signal_offsets[ev + 1] - signal_offsets[ev]);
    }
    Span<const PlaneHit> event_plane_hits(std::size_t ev) const {
        return Span<const PlaneHit>(plane_hits).subspan(
            plane_hit_offsets[ev], plane_hit_offsets[ev + 1] - plane_hit_offsets[ev]);
    }
    Span<const Cluster> event_clusters(std::size_t ev) const {
        return Span<const Cluster>(clusters).subspan(
            cluster_offsets[ev], cluster_offsets[ev + 1] - cluster_offsets[ev]);
    }
    Span<const ClusterMember> event_members(std::size_t ev) const {
        return Span<const ClusterMember>(cluster_members).subspan(
            member_offsets[ev], member_offsets[ev + 1] - member_offsets[ev]);
    }
    Span<const Track> event_tracks(std::size_t ev) const {
        return Span<const Track>(tracks).subspan(
            track_offsets[ev], track_offsets[ev + 1] - track_offsets[ev]);
    }
};

} // namespace gr
