#pragma once

#include "calib.hpp"
#include "event.hpp"

#include <array>
#include <bitset>
#include <cstdint>

namespace gr {

// Mask bits belong to expected hardware IDs, never to arrival positions.
struct FemQuality {
    std::uint32_t expected{0};
    std::uint32_t received{0};
    std::uint32_t flags{0};
};

inline FemQuality classify_boards(Span<const ObservedBoard> boards, const DetectorCalib* c) {
    FemQuality q;
    if (!c || c->expected_fems.empty()) return q;
    const auto n = c->expected_fems.size();
    q.expected = n >= 32 ? UINT32_MAX : (1u << n) - 1u;
    for (std::size_t i = 0; i < boards.size(); ++i) {
        const int slot = c->lookup_exact_fem_slot(boards[i].fem_id);
        if (slot < 0 || slot >= 32) {
            if (slot < 0) q.flags |= event_status::kUnknownFem;
            for (std::size_t j = 0; j < i; ++j) {
                if (boards[j].fem_id == boards[i].fem_id) q.flags |= event_status::kDuplicateFem;
            }
            continue;
        }
        const auto bit = 1u << slot;
        if (q.received & bit) q.flags |= event_status::kDuplicateFem;
        q.received |= bit;
    }
    if (q.received != q.expected) q.flags |= event_status::kMissingFem;
    // The persisted mask is limited to 32 slots. Still check the rest by ID.
    for (std::size_t i = 32; i < n; ++i) {
        bool found = false;
        for (const auto& b : boards) found |= (b.fem_id == c->expected_fems[i].fem_id);
        if (!found) q.flags |= event_status::kMissingFem;
    }
    return q;
}

inline void apply_fem_quality(EventBatch& batch, const DetectorCalib* c) {
    if (!c || c->expected_fems.empty() || batch.board_offsets.size() != batch.num_events() + 1) return;
    for (std::size_t i = 0; i < batch.num_events(); ++i) {
        const auto q = classify_boards(batch.event_boards(i), c);
        auto& status = batch.status_flags[i];
        // Preserve missing-adjacent evidence encoded in older files with complete board masks.
        const bool neighbour = (status & event_status::kMissingAdjacentFem) ||
            ((status & event_status::kMissingFem) &&
             batch.expected_fem_mask[i] == batch.received_fem_mask[i]);
        batch.expected_fem_mask[i] = q.expected;
        batch.received_fem_mask[i] = q.received;
        status &= ~(event_status::kUnknownFem | event_status::kDuplicateFem | event_status::kMissingFem);
        status |= q.flags;
        if (neighbour) status |= event_status::kMissingFem;
    }
}

// 0-based wire indexing: X1/X2: 0..191, U1/U2: 0..207.
inline std::array<bool, 4> planes_with_three_wires(Span<const PlaneHit> hits) {
    std::array<std::bitset<208>, 4> wires{};
    for (const auto& h : hits) {
        if (h.plane < 4 && h.wire >= 0 && h.wire < ((h.plane % 2) ? 208 : 192)) {
            wires[h.plane].set(static_cast<std::size_t>(h.wire));
        }
    }
    return {{wires[0].count() >= 3, wires[1].count() >= 3,
             wires[2].count() >= 3, wires[3].count() >= 3}};
}

inline bool reconstructed_reference_event(const EventBatch& b, std::size_t i) {
    if (b.reference_count[i] != 1) return false;
    for (const auto& trk : b.event_tracks(i)) {
        if (trk.track_id == 1) return true;
    }
    return false;
}

} // namespace gr
