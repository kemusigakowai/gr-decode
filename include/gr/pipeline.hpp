#pragma once

#include "calib.hpp"
#include "event.hpp"
#include "event_builder.hpp"
#include "span.hpp"
#include "storage.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <vector>

namespace gr {

// Select the unique representative track for an event:
// among tracks with `track_id == 1`, return the one with minimum `ssr` (first wins on ties),
// or `nullptr` if none qualify.
const Track* select_best_track(Span<const Track> tracks) noexcept;

// Compute per-event plastic coincidence summary (PS1..PS3 straight & attenuated) and RF timing.
// `pla_tot_geo_ns` and `pla_tdiff_ns` are populated only when `npair == 1`, else NaN.
// `rf_time_ns` is `t_rf - t_ref` for the RF hit closest to the unique reference time
// (ties prefer `t_rf >= t_ref`), or NaN if RF is disabled, reference is not unique, or no RF hit exists.
PlasticSummary compute_plastic_summary(Span<const CalibratedSignal> signals,
                                       const DetectorCalib& calib) noexcept;

// Clusterize calibrated hits belonging to a single VDC plane (`0:x1, 1:u1, 2:x2, 3:u2`).
// Appends produced clusters to `out_clusters` and their members to `out_members`.
// `member_base_offset` is added to each cluster's `[member_begin, member_end)` slice indices.
void clusterize_plane(std::uint8_t plane,
                      Span<const PlaneHit> plane_hits,
                      const PipelineOptions& opts,
                      std::vector<Cluster>& out_clusters,
                      std::vector<ClusterMember>& out_members,
                      std::uint32_t member_base_offset = 0);

// Solve the 4-plane focal-plane track from one cluster per plane (0-based `pos_wire`).
// Keeps unclamped true `ssr`, populates `cluster_pos_wire[4]`, always computes `delta_percent`
// when `x_mm` is finite, and leaves `momentum_mev_c` / `kinetic_energy_mev` as NaN when
// `calib.kinematics.central_momentum_mev_c <= 0`.
Track build_focal_track(const std::array<const Cluster*, 4>& cs,
                        const std::array<std::uint8_t, 4>& labels,
                        const std::array<std::int32_t, 4>& c_indices,
                        const DetectorCalib& calib,
                        const PipelineOptions& opts);

// Stateful deterministic streaming GR physics processor: preserves cumulative ReconStats
// and cumulative focal-plane spectrum across micro-batches in bounded O(1) RAM.
class GrPipelineSession {
public:
    GrPipelineSession(const DetectorCalib& calib, PipelineOptions opts = {});

    void process_batch(EventBatch& micro_batch);

    // Reset per-batch accumulators so a worker slot yields only the next batch's delta.
    void reset_batch_accumulators();

    const RunProvenance& provenance() const noexcept { return provenance_; }
    const FocalSpectrum1D& focal_x_spectrum() const noexcept { return focal_x_spectrum_; }

private:
    void verify_batch_runs(const EventBatch& batch);

    const DetectorCalib& calib_;
    PipelineOptions opts_;
    RunProvenance provenance_{};
    FocalSpectrum1D focal_x_spectrum_{};
    std::array<bool, 4> group_single_id_{{false, false, false, false}};
    struct Scratch;
    std::shared_ptr<Scratch> scratch_{};
};

struct StreamingRunResult {
    ContainerMetadata container{};
    TriggerAssociationSummary trigger_summary{};
    RunProvenance provenance{};
    FocalSpectrum1D focal_x_spectrum{};
};

// Execute deterministic GR reconstruction over .dat / .grraw / .grd in bounded O(1) memory micro-batches.
StreamingRunResult run_streaming_pipeline(
    const std::filesystem::path& input_path,
    const DetectorCalib& calib,
    EventBuilderOptions builder_opts,
    const PipelineOptions& pipe_opts,
    std::size_t micro_batch_events = 2048,
    const std::function<void(const EventBatch&)>& on_micro_batch = {},
    bool allow_truncated_recovery = false);

// Convenience single-batch wrapper.
void run_gr_physics_pipeline(EventBatch& batch,
                             const DetectorCalib& calib,
                             const PipelineOptions& opts = {});

} // namespace gr
