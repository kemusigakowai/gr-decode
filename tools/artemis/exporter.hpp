#pragma once

#include "profile.hpp"
#include <gr/decode.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace gr::artemis {

struct SideHit {
    double t{0.0};
    double q{0.0};
    Signal* ptr{nullptr};
};

struct FillScratch {
    std::array<std::vector<SideHit>, 12> sides{};
    std::vector<double> ref_times{};

    void clear() noexcept {
        for (auto& v : sides) v.clear();
        ref_times.clear();
    }
};

inline void fill_event(Row& row,
                       FillScratch& scratch,
                       gr::EventView e,
                       Long64_t number,
                       bool has_header,
                       double track_max_ssr,
                       const gr::DetectorCalib& calib) {
    for (int i = 0; i < Count; ++i) {
        auto* a = row.arrays[i];
        if (!a || a->GetEntriesFast() == 0) continue;
        if (needs_clear_c(i)) {
            a->Clear("C");
        } else {
            a->Clear();
        }
    }
    scratch.clear();

    if (has_header) {
        require(e.hbf_id().has_value(), "header requires an HBF number");
        require(number <= std::numeric_limits<int>::max() &&
                    e.run() <= std::numeric_limits<int>::max(),
                "event header exceeds Artemis integer range");
        row.header->SetRunName("run");
        row.header->SetRunNumber(static_cast<int>(e.run()));
        row.header->SetTimestamp(*e.hbf_id());
        row.header->SetEventNumber(static_cast<int>(number));
        row.header->SetEventNumberTotal(static_cast<int>(number));
    }

    if (row.arrays[Tracks]) {
        for (const auto& t : e.tracks()) {
            auto& out = row.append<Track>(Tracks);
            out.Init(4);
            out.SetNPlaneValid(4);
            out.SetNParameter(4);
            out.SetNCombination(1);
            out.SetTimestamp(t.reference_ns);
            out.SetTrack(t.x_mm, t.y_mm, 0, t.a_slope, t.b_slope);
            // Clamp SSR for Artemis compatibility (gr-decode keeps unclamped SSR internally).
            out.SetSSR(std::min(t.ssr, track_max_ssr));
            out.SetTrackingID(t.track_id);
        }
    }

    // Boundary conversion #1: PlaneHit::wire (0-based) -> TMWDCHitData::DetID (1-based)
    for (const auto& h : e.plane_hits()) {
        if (h.plane >= 4) continue;
        const int slot = kHitSlot[static_cast<std::size_t>(h.plane)];
        if (!row.arrays[slot]) continue;
        auto& out = row.append<Hit>(slot);
        out.SetDetID(h.wire + 1);
        out.SetTiming(h.dt_ns);
        out.SetTimestamp(h.reference_ns);
        out.SetCharge(h.tot_ns);
        out.SetDriftLength(h.drift_mm);
    }

    // Boundary conversions #2 & #3:
    //   Cluster::pos_wire (0-based)     -> TVDCCluster::HitPos (1-based)
    //   ClusterMember::wire (0-based)   -> TVDCCluster::HitID  (1-based)
    // Note: kClusterSlot maps plane {0:X1, 1:U1, 2:X2, 3:U2} to canonical Artemis slot order.
    for (const auto& c : e.clusters()) {
        if (c.plane >= 4) continue;
        const int slot = kClusterSlot[static_cast<std::size_t>(c.plane)];
        if (!row.arrays[slot]) continue;
        auto& out = row.append<Cluster>(slot);
        const auto members = e.cluster_members(c);
        const int n = static_cast<int>(members.size());
        out.Init2(n);
        out.SetTimestamp(c.reference_ns);
        out.SetHitPos(c.pos_wire + 1.0);
        out.SetHitAngle(c.angle);
        out.SetClustID(0);
        out.SetClustSize(n);
        out.SetClustnum(n);
        out.SetClustnum2(n);
        for (int j = 0; j < n; ++j) {
            const auto& m = members[static_cast<std::size_t>(j)];
            out.SetHitID(j, m.wire + 1);
            out.SetHitTiming(j, m.dt_ns);
            out.SetHitDL(j, m.signed_drift_mm);
        }
    }

    const bool need_str_pairs =
        row.arrays[Straight1] || row.arrays[Straight2] || row.arrays[Straight3];
    const bool need_att_pairs =
        row.arrays[Attenuated1] || row.arrays[Attenuated2] || row.arrays[Attenuated3];
    const bool need_str_sides = need_str_pairs || (row.arrays[VdcDt] != nullptr);
    const bool need_att_sides = need_att_pairs;

    const bool has_raw_offsets = (e.slot + 1 < e.batch.raw_hit_offsets.size());
    const std::size_t raw_lo = has_raw_offsets ? e.batch.raw_hit_offsets[e.slot] : 0;
    const std::size_t raw_hi = has_raw_offsets ? e.batch.raw_hit_offsets[e.slot + 1] : 0;

    const auto sigs = e.signals();
    std::size_t vdc_begin = sigs.size();
    std::size_t vdc_end = 0;

    for (std::size_t si = 0; si < sigs.size(); ++si) {
        const auto& s = sigs[si];
        int raw_slot = -1;
        int cal_slot = -1;
        switch (s.category) {
        case gr::signal_cat::kPlasticStraight:
            raw_slot = StraightRaw;
            cal_slot = Straight;
            break;
        case gr::signal_cat::kPlasticAttenuated:
            raw_slot = AttenuatedRaw;
            cal_slot = Attenuated;
            break;
        case gr::signal_cat::kVdc:
            raw_slot = VdcRaw;
            cal_slot = Vdc;
            if (vdc_begin == sigs.size()) vdc_begin = si;
            vdc_end = si + 1;
            break;
        case gr::signal_cat::kRf:
            raw_slot = RfRaw;
            cal_slot = Rf;
            break;
        default: continue;
        }

        if (row.arrays[raw_slot]) {
            require(has_raw_offsets && s.raw_hit_offset >= raw_lo && s.raw_hit_offset < raw_hi &&
                        s.raw_hit_offset < e.batch.raw_hits.size(),
                    "raw branch requested, but input does not preserve raw hits");
            const auto& rh = e.batch.raw_hits[s.raw_hit_offset];
            auto& out = row.append<Signal>(raw_slot);
            out.SetID(s.detector_id);
            out.SetTiming(static_cast<double>(rh.raw_tdc));
            out.SetCharge(static_cast<double>(rh.raw_tot));
            out.SetTimestamp(0);
        }

        if (row.arrays[cal_slot]) {
            auto& out = row.append<Signal>(cal_slot);
            out.SetID(s.detector_id);
            out.SetTiming(s.time_ns);
            out.SetCharge(s.tot_ns);
            out.SetTimestamp(0);
        }

        if (cal_slot == Straight || cal_slot == Attenuated) {
            require(s.detector_id >= 0 && s.detector_id < 6, "invalid plastic ID");
            const bool is_str = (cal_slot == Straight);
            const auto sid = static_cast<std::size_t>(s.detector_id);
            const int side_slot = is_str ? kStraightSideSlot[sid] : kAttenuatedSideSlot[sid];
            Signal* side_ptr = nullptr;
            if (row.arrays[side_slot]) {
                auto& out = row.append<Signal>(side_slot);
                out.SetID(0);
                out.SetAuxID(s.detector_id);
                out.SetTiming(s.time_ns);
                out.SetCharge(s.tot_ns);
                out.SetTimestamp(0);
                side_ptr = &out;
            }
            if (is_str ? need_str_sides : need_att_sides) {
                scratch.sides[(is_str ? 0u : 6u) + sid].push_back(
                    SideHit{s.time_ns, s.tot_ns, side_ptr});
            }
        }
    }

    // Two-sided plastic synthesis (TTwoSidedPlasticCalibrationProcessor::ProcessByTimeDiff)
    for (int g = 0; g < 2; ++g) {
        const bool is_str = (g == 0);
        for (std::size_t p = 0; p < 3; ++p) {
            const int pair_slot = is_str ? kStraightPairSlot[p] : kAttenuatedPairSlot[p];
            if (!row.arrays[pair_slot]) continue;
            const auto& lefts = scratch.sides[(is_str ? 0u : 6u) + 2u * p];
            const auto& rights = scratch.sides[(is_str ? 0u : 6u) + 2u * p + 1u];
            Int_t hit_id = 0;
            for (const auto& l : lefts) {
                for (const auto& r : rights) {
                    const double tdiff = l.t - r.t;
                    if (std::abs(tdiff) > calib.pl_coincidence_ns) continue;
                    auto& out = row.append<TwoSided>(pair_slot);
                    out.SetDetID(0);
                    out.SetHitID(++hit_id);
                    out.SetTiming(0.5 * (l.t + r.t));
                    out.SetTDiff(tdiff);
                    out.SetQDiff(art::kInvalidD);
                    out.SetTimestamp(0);
                    const double qprod = l.q * r.q;
                    out.SetCharge((l.q >= 0.0 && r.q >= 0.0 && std::isfinite(qprod))
                                      ? std::sqrt(qprod)
                                      : art::kInvalidD);
                    out.SetT1(l.t);
                    out.SetT2(r.t);
                    out.SetQ1(l.q);
                    out.SetQ2(r.q);
                    out.SetTDiff1(art::kInvalidD);
                    out.SetTDiff2(art::kInvalidD);
                    if (l.ptr) {
                        out.SetSide1(l.ptr);
                        out.ValidateHit(TwoSided::kT1);
                        if (std::isfinite(l.q)) out.ValidateHit(TwoSided::kQ1);
                    }
                    if (r.ptr) {
                        out.SetSide2(r.ptr);
                        out.ValidateHit(TwoSided::kT2);
                        if (std::isfinite(r.q)) out.ValidateHit(TwoSided::kQ2);
                    }
                }
            }
        }
    }

    // VDC reference-subtracted timing (TTimingSubtractionProcessor::ProcessByTimeDiff)
    if (row.arrays[VdcDt]) {
        if (calib.pl_ref_left_id >= 0 && calib.pl_ref_left_id < 6 &&
            calib.pl_ref_right_id >= 0 && calib.pl_ref_right_id < 6) {
            const auto& lefts = scratch.sides[static_cast<std::size_t>(calib.pl_ref_left_id)];
            const auto& rights = scratch.sides[static_cast<std::size_t>(calib.pl_ref_right_id)];
            for (const auto& l : lefts) {
                for (const auto& r : rights) {
                    if (std::abs(l.t - r.t) <= calib.pl_coincidence_ns) {
                        scratch.ref_times.push_back(0.5 * (l.t + r.t));
                    }
                }
            }
        } else {
            for (const auto& l : e.signals()) {
                if (l.category != gr::signal_cat::kPlasticStraight ||
                    l.detector_id != calib.pl_ref_left_id) {
                    continue;
                }
                for (const auto& r : e.signals()) {
                    if (r.category == gr::signal_cat::kPlasticStraight &&
                        r.detector_id == calib.pl_ref_right_id &&
                        std::abs(l.time_ns - r.time_ns) <= calib.pl_coincidence_ns) {
                        scratch.ref_times.push_back(0.5 * (l.time_ns + r.time_ns));
                    }
                }
            }
        }

        if (!scratch.ref_times.empty() && vdc_begin < vdc_end) {
            for (std::size_t si = vdc_begin; si < vdc_end; ++si) {
                const auto& s = sigs[si];
                if (s.category != gr::signal_cat::kVdc) continue;
                for (double ref_t : scratch.ref_times) {
                    const double dt = s.time_ns - ref_t;
                    if (!(dt > calib.vdc_dt_min_ns && dt < calib.vdc_dt_max_ns)) continue;
                    auto& out = row.append<Signal>(VdcDt);
                    out.SetID(s.detector_id);
                    out.SetTiming(dt);
                    out.SetCharge(s.tot_ns);
                    out.SetTimestamp(ref_t);
                }
            }
        }
    }
}

} // namespace gr::artemis
