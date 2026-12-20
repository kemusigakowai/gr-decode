#pragma once

#include "pipeline.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>

namespace gr {

// Non-owning view into one event slot of an EventBatch.
// All spans and references expire when the streaming callback returns.
struct EventView {
    const EventBatch& batch;
    std::size_t slot;
    const DetectorCalib* calib{nullptr};

    std::uint64_t index() const { return batch.event_index[slot]; }
    std::uint64_t run() const { return batch.run[slot]; }
    std::uint32_t status() const { return batch.status_flags[slot]; }
    std::uint32_t reference_count() const { return batch.reference_count[slot]; }

    std::optional<std::uint32_t> hbf_id() const {
        if (!batch.has_heartbeat[slot]) return std::nullopt;
        return batch.hbf_id[slot];
    }
    std::optional<std::uint32_t> trigger_time_4ns() const {
        if (!batch.has_trigger[slot]) return std::nullopt;
        return batch.trigger_time_4ns[slot];
    }
    bool window_complete() const {
        return (batch.tf_type[slot] & 0xe000u) == 0 && batch.trigger_window_flags[slot] == 0;
    }

    Span<const ObservedBoard> boards() const { return batch.event_boards(slot); }
    Span<const RawHit> raw_hits() const { return batch.event_raw_hits(slot); }
    Span<const CalibratedSignal> signals() const { return batch.event_signals(slot); }
    Span<const PlaneHit> plane_hits() const { return batch.event_plane_hits(slot); }
    Span<const Cluster> clusters() const { return batch.event_clusters(slot); }
    Span<const ClusterMember> members() const { return batch.event_members(slot); }
    Span<const Track> tracks() const { return batch.event_tracks(slot); }

    // Representative good-fit track (track_id == 1 with minimum ssr), or nullptr if none.
    const Track* best_track() const noexcept { return select_best_track(tracks()); }

    // Per-event plastic coincidence summary (PS1..PS3) and RF timing relative to unique t_ref.
    PlasticSummary plastic_summary() const {
        if (!calib) {
            throw std::logic_error("EventView::plastic_summary() requires a non-null DetectorCalib*");
        }
        return compute_plastic_summary(signals(), *calib);
    }

    // Indices are local to this event. Pruned collections cannot be dereferenced.
    const Cluster& track_cluster(std::size_t track, std::size_t constituent) const {
        if (track >= tracks().size()) throw std::out_of_range("track index");
        const auto i = tracks()[track].cluster_indices.at(constituent);
        if (i < 0 || static_cast<std::size_t>(i) >= clusters().size()) {
            throw std::out_of_range("cluster unavailable");
        }
        return clusters()[static_cast<std::size_t>(i)];
    }

    Span<const ClusterMember> cluster_members(const Cluster& c) const {
        if (c.member_begin < batch.member_offsets[slot] ||
            c.member_end > batch.member_offsets[slot + 1] ||
            c.member_end < c.member_begin) {
            throw std::out_of_range("cluster members unavailable");
        }
        return members().subspan(c.member_begin - batch.member_offsets[slot],
                                 c.member_end - c.member_begin);
    }

    const PlaneHit& member_hit(const ClusterMember& m) const {
        if (m.hit_index >= plane_hits().size()) throw std::out_of_range("plane hit unavailable");
        return plane_hits()[m.hit_index];
    }
};

// Borrows `calib` for FEM checks and event slicing. Stored GRD events are not re-sliced.
inline EventBuilderOptions slicing_options(const DetectorCalib& calib) {
    EventBuilderOptions options{};
    options.before_ticks_4ns = calib.slicer_before_ticks;
    options.after_ticks_4ns = calib.slicer_after_ticks;
    options.full_hw_trigger = calib.full_hw_trigger;
    options.hbf_order = calib.hbf_order;
    options.full_hbf = calib.full_hbf;
    options.calib = &calib;
    return options;
}
inline EventBuilderOptions slicing_options(const DetectorCalib&&) = delete;

// High-level Layer 3 streaming entry point: decodes and reconstructs every event in bounded RAM.
template <class Callback>
StreamingRunResult for_each_event(const std::filesystem::path& path,
                                  const CalibConfig& cfg,
                                  Callback&& visit,
                                  std::size_t batch_size = 2048) {
    return run_streaming_pipeline(
        path,
        cfg.calib,
        slicing_options(cfg.calib),
        cfg.pipeline_opts,
        batch_size,
        [&](const EventBatch& batch) {
            for (std::size_t i = 0; i < batch.num_events(); ++i) {
                visit(EventView{batch, i, &cfg.calib});
            }
        });
}

} // namespace gr
