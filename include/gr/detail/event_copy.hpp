#pragma once

#include "../event.hpp"

namespace gr::detail::storage {

inline void copy_single_event(const EventBatch& src,
                              std::size_t ev,
                              std::uint64_t new_ev_idx,
                              EventBatch& dst) {
    dst.event_index.push_back(new_ev_idx);
    dst.run.push_back(src.run[ev]);
    dst.frame_seq.push_back(src.frame_seq[ev]);
    dst.file_offset.push_back(src.file_offset[ev]);
    dst.tf_id.push_back(src.tf_id[ev]);
    dst.tf_type.push_back(src.tf_type[ev]);
    dst.has_heartbeat.push_back(src.has_heartbeat[ev]);
    dst.hbf_id.push_back(src.hbf_id[ev]);
    dst.has_trigger.push_back(src.has_trigger[ev]);
    dst.meta_frame_seq.push_back(src.meta_frame_seq[ev]);
    dst.trigger_index.push_back(src.trigger_index[ev]);
    dst.trigger_time_4ns.push_back(src.trigger_time_4ns[ev]);
    dst.trigger_raw_type.push_back(src.trigger_raw_type[ev]);
    dst.trigger_window_flags.push_back(src.trigger_window_flags[ev]);
    dst.trigger_status.push_back(src.trigger_status[ev]);
    dst.expected_fem_mask.push_back(src.expected_fem_mask[ev]);
    dst.received_fem_mask.push_back(src.received_fem_mask[ev]);
    dst.status_flags.push_back(src.status_flags[ev]);
    dst.reference_count.push_back(0);

    const auto brds = src.event_boards(ev);
    dst.boards.insert(dst.boards.end(), brds.begin(), brds.end());
    dst.board_offsets.push_back(dst.boards.size());

    const auto rhs = src.event_raw_hits(ev);
    dst.raw_hits.insert(dst.raw_hits.end(), rhs.begin(), rhs.end());
    dst.raw_hit_offsets.push_back(dst.raw_hits.size());

    dst.signal_offsets.push_back(dst.signals.size());
    dst.plane_hit_offsets.push_back(dst.plane_hits.size());
    dst.cluster_offsets.push_back(dst.clusters.size());
    dst.member_offsets.push_back(dst.cluster_members.size());
    dst.track_offsets.push_back(dst.tracks.size());
}

} // namespace gr::detail::storage
