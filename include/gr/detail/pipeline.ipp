#pragma once

#ifndef GR_DETAIL_DEF
#define GR_DETAIL_DEF
#endif

#include "../pipeline.hpp"
#include "../quality.hpp"
#include "../storage.hpp"
#include "chunk_workers.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

namespace gr {
namespace detail::pipeline {

struct WorkSignal {
    int id{0};
    double t{0.0};
    double q{0.0};
    std::uint32_t raw_hit_offset{0};
};

struct TempCluster {
    std::uint8_t plane{0};
    double pos_wire{0.0}; // 0-based
    double angle{0.0};
    double reference_ns{0.0};
    std::array<ClusterMember, 16> members{};
    std::size_t num_members{0};
};

template <class T, class Less>
inline void stable_order(std::vector<T>& v, std::vector<T>& tmp, Less less) {
    if (v.size() <= 32) {
        for (std::size_t i = 1; i < v.size(); ++i) {
            if (!less(v[i], v[i - 1])) continue;
            const T item = v[i];
            std::size_t j = i;
            do {
                v[j] = v[j - 1];
                --j;
            } while (j && less(item, v[j - 1]));
            v[j] = item;
        }
        return;
    }
    tmp.resize(v.size());
    for (std::size_t width = 1; width < v.size(); width *= 2) {
        for (std::size_t i = 0; i < v.size(); i += 2 * width) {
            auto mid = v.begin() + static_cast<std::ptrdiff_t>(std::min(i + width, v.size()));
            auto end = v.begin() + static_cast<std::ptrdiff_t>(std::min(i + 2 * width, v.size()));
            std::merge(v.begin() + static_cast<std::ptrdiff_t>(i),
                       mid, mid, end,
                       tmp.begin() + static_cast<std::ptrdiff_t>(i),
                       less);
        }
        v.swap(tmp);
    }
}

struct ClusterScratch {
    std::vector<PlaneHit> sort_buf;
    std::vector<PlaneHit> sorted_by_dt;
    std::vector<std::vector<PlaneHit>> tgroups;
    std::vector<Span<const PlaneHit>> by_wire;
    std::vector<TempCluster> clusters;
};

// Centered least-squares linear fit over consecutive 0-based wires.
// Subtracting x_mean guarantees strict translation invariance and avoids cancellation.
inline bool fit_plane_cluster(std::uint8_t plane,
                              Span<const Span<const PlaneHit>> wires,
                              double pitch_factor,
                              TempCluster& out) {
    const std::size_t n = wires.size();
    if (n == 0 || n > 16) return false;

    constexpr std::uint64_t kMaxClusterCombinations = 65536;
    const std::uint64_t sign_combos = 1ull << (n - 1);
    if (sign_combos > kMaxClusterCombinations) return false;
    std::uint64_t total_evals = sign_combos;
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint64_t mult = wires[i].size();
        if (mult == 0) return false;
        if (mult > kMaxClusterCombinations / total_evals) return false;
        total_evals *= mult;
    }

    std::array<double, 16> xs{};
    std::array<double, 16> us{};
    double x_sum = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        xs[i] = static_cast<double>(wires[i][0].wire);
        x_sum += xs[i];
    }
    const double inv_n = 1.0 / static_cast<double>(n);
    const double x_mean = x_sum * inv_n;

    double suu = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        us[i] = xs[i] - x_mean;
        suu += us[i] * us[i];
    }
    if (suu == 0.0) return false;

    const double inv_suu = 1.0 / suu;

    bool has_best = false;
    double best_chi2 = std::numeric_limits<double>::infinity();
    double best_slope = 0.0;
    double best_y_mean = 0.0;
    std::array<std::uint32_t, 16> best_hit{};
    std::array<double, 16> best_dt{};
    std::array<double, 16> best_signed_drift{};

    std::array<std::size_t, 16> idx{};
    std::array<const PlaneHit*, 16> chosen{};
    std::array<double, 16> ys{};
    std::array<double, 16> ds{};

    auto eval_mask = [&](unsigned mask) {
        double y_sum = 0.0;
        double suy = 0.0;
        for (std::size_t i = 0; i < n; ++i) {
            const double d = ds[i];
            ys[i] = ((mask >> i) & 1u) ? d : -d;
            y_sum += ys[i];
            suy += us[i] * ys[i];
        }
        const double y_mean = y_sum * inv_n;
        const double slope = suy / suu;
        double chi2 = 0.0;
        for (std::size_t i = 0; i < n; ++i) {
            const double r = (ys[i] - y_mean) - slope * us[i];
            chi2 += r * r;
        }
        const double tie_tol = 1e-12 * std::max(1.0, best_chi2);
        if (!has_best || chi2 + tie_tol < best_chi2) {
            has_best = true;
            best_chi2 = chi2;
            best_slope = slope;
            best_y_mean = y_mean;
            for (std::size_t i = 0; i < n; ++i) {
                best_hit[i] = chosen[i]->event_hit_index;
                best_dt[i] = chosen[i]->dt_ns;
                best_signed_drift[i] = ys[i];
            }
        }
    };

    for (;;) {
        bool all_finite = true;
        for (std::size_t i = 0; i < n; ++i) {
            chosen[i] = &wires[i][idx[i]];
            ds[i] = chosen[i]->drift_mm;
            if (!std::isfinite(ds[i])) {
                all_finite = false;
                break;
            }
        }

        if (all_finite) {
            const unsigned max_mask = 1u << (n - 1);
            if (n < 4) {
                for (unsigned mask = 0; mask < max_mask; ++mask) {
                    eval_mask(mask);
                }
            } else {
                double sdd = 0.0;
                double y_sum = 0.0;
                double suy = 0.0;
                for (std::size_t i = 0; i < n; ++i) {
                    const double d = ds[i];
                    sdd += d * d;
                    y_sum -= d;
                    suy -= us[i] * d;
                }
                const double margin = 1e-7 * (1.0 + sdd);
                double min_est = best_chi2;
                struct Cand {
                    unsigned mask;
                    double est;
                };
                Cand cands[64];
                std::size_t ncands = 0;
                bool overflow = false;

                unsigned mask = 0;
                for (unsigned g = 0; g < max_mask; ++g) {
                    if (g != 0) {
                        const unsigned next_mask = g ^ (g >> 1);
                        const unsigned b = static_cast<unsigned>(__builtin_ctz(g));
                        const double delta = ((next_mask >> b) & 1u) ? (2.0 * ds[b]) : (-2.0 * ds[b]);
                        y_sum += delta;
                        suy += us[b] * delta;
                        mask = next_mask;
                    }
                    const double y_mean = y_sum * inv_n;
                    const double slope = suy * inv_suu;
                    const double est = sdd - y_sum * y_mean - slope * suy;
                    if (est < min_est) min_est = est;
                    if (est <= min_est + margin) {
                        if (ncands == 64) {
                            std::size_t keep = 0;
                            const double thresh = min_est + margin;
                            for (std::size_t ci = 0; ci < ncands; ++ci) {
                                if (cands[ci].est <= thresh) cands[keep++] = cands[ci];
                            }
                            ncands = keep;
                            if (ncands == 64) {
                                overflow = true;
                                break;
                            }
                        }
                        cands[ncands++] = Cand{mask, est};
                    }
                }

                if (overflow) {
                    for (unsigned m = 0; m < max_mask; ++m) {
                        eval_mask(m);
                    }
                } else {
                    const double thresh = min_est + margin;
                    std::size_t keep = 0;
                    for (std::size_t ci = 0; ci < ncands; ++ci) {
                        if (cands[ci].est <= thresh) cands[keep++] = cands[ci];
                    }
                    std::sort(cands, cands + keep, [](const Cand& a, const Cand& b) {
                        return a.mask < b.mask;
                    });
                    for (std::size_t ci = 0; ci < keep; ++ci) {
                        eval_mask(cands[ci].mask);
                    }
                }
            }
        }

        std::size_t k = 0;
        for (; k < n; ++k) {
            if (++idx[k] < wires[k].size()) break;
            idx[k] = 0;
        }
        if (k == n) break;
    }

    if (!has_best || best_slope == 0.0) return false;

    out.plane = plane;
    out.pos_wire = x_mean - best_y_mean / best_slope;
    out.angle = pitch_factor / best_slope;
    out.reference_ns = wires[0][0].reference_ns;
    out.num_members = n;
    for (std::size_t i = 0; i < n; ++i) {
        out.members[i] = ClusterMember{
            0,
            static_cast<std::int16_t>(wires[i][0].wire),
            best_dt[i],
            best_signed_drift[i],
            best_hit[i]};
    }
    return true;
}

inline void clusterize_plane_scratch(std::uint8_t plane,
                                     Span<const PlaneHit> plane_hits,
                                     const PipelineOptions& opts,
                                     ClusterScratch& cs,
                                     bool one_reference) {
    cs.clusters.clear();
    if (plane_hits.empty()) return;

    cs.sorted_by_dt.assign(plane_hits.begin(), plane_hits.end());
    stable_order(cs.sorted_by_dt, cs.sort_buf,
                 [](const PlaneHit& a, const PlaneHit& b) { return a.dt_ns < b.dt_ns; });

    std::size_t tgroups_used = 0;
    if (one_reference && opts.cluster_time_window_ns > 0.0) {
        if (cs.tgroups.empty()) cs.tgroups.emplace_back();
        cs.tgroups[0].swap(cs.sorted_by_dt);
        tgroups_used = 1;
    } else {
        for (const auto& h : cs.sorted_by_dt) {
            bool placed = false;
            for (std::size_t gi = 0; gi < tgroups_used; ++gi) {
                auto& g = cs.tgroups[gi];
                for (const auto& other : g) {
                    if (std::abs(h.reference_ns - other.reference_ns) < opts.cluster_time_window_ns) {
                        g.push_back(h);
                        placed = true;
                        break;
                    }
                }
                if (placed) break;
            }
            if (!placed) {
                if (tgroups_used == cs.tgroups.size()) {
                    cs.tgroups.emplace_back();
                }
                auto& ng = cs.tgroups[tgroups_used++];
                ng.clear();
                ng.push_back(h);
            }
        }
    }

    for (std::size_t gi = 0; gi < tgroups_used; ++gi) {
        auto& g = cs.tgroups[gi];
        if (g.size() < opts.cluster_min_hits || g.size() > opts.cluster_max_hits) continue;
        stable_order(g, cs.sort_buf,
                     [](const PlaneHit& a, const PlaneHit& b) { return a.wire < b.wire; });

        cs.by_wire.clear();
        std::size_t ws = 0;
        while (ws < g.size()) {
            std::size_t we = ws + 1;
            while (we < g.size() && g[we].wire == g[ws].wire) ++we;
            cs.by_wire.emplace_back(g.data() + ws, we - ws);
            ws = we;
        }

        std::size_t run_start = 0;
        while (run_start < cs.by_wire.size()) {
            std::size_t run_end = run_start + 1;
            while (run_end < cs.by_wire.size() &&
                   cs.by_wire[run_end].front().wire == cs.by_wire[run_end - 1].front().wire + 1) {
                ++run_end;
            }
            if (run_end - run_start >= opts.cluster_min_wires) {
                Span<const Span<const PlaneHit>> consecutive(
                    cs.by_wire.data() + run_start, run_end - run_start);
                cs.clusters.emplace_back();
                if (!fit_plane_cluster(plane, consecutive, opts.cluster_pitch_factor, cs.clusters.back())) {
                    cs.clusters.pop_back();
                }
            }
            run_start = run_end;
        }
    }
}

inline bool fill_spectrum_bin(FocalSpectrum1D& spec,
                              const Track& trk,
                              const PipelineOptions& opts) noexcept {
    const double thx = trk.thx_deg();
    const double y_proj = trk.y_mm + opts.y_proj_z_mm * trk.b_slope;
    if (thx > opts.thx_min_deg && thx < opts.thx_max_deg &&
        y_proj > opts.y_min_mm && y_proj < opts.y_max_mm) {
        spec.fill(trk.x_mm);
        return true;
    }
    return false;
}

} // namespace detail::pipeline

GR_DETAIL_DEF const Track* select_best_track(Span<const Track> tracks) noexcept {
    const Track* best = nullptr;
    for (const auto& t : tracks) {
        if (t.track_id != 1 || !std::isfinite(t.ssr)) continue;
        if (!best || t.ssr < best->ssr) {
            best = &t;
        }
    }
    return best;
}

GR_DETAIL_DEF PlasticSummary compute_plastic_summary(Span<const CalibratedSignal> signals,
                                                     const DetectorCalib& calib) noexcept {
    PlasticSummary out{};
    const double win = calib.pl_coincidence_ns;

    struct HitTQ {
        double t;
        double q;
    };
    constexpr std::size_t kPlaCap = 8;

    std::array<std::array<std::array<HitTQ, kPlaCap>, 2>, 3> str_hits{};
    std::array<std::array<std::size_t, 2>, 3> str_cnt{};
    std::array<std::array<std::array<HitTQ, kPlaCap>, 2>, 3> att_hits{};
    std::array<std::array<std::size_t, 2>, 3> att_cnt{};
    std::size_t rf_cnt = 0;
    std::size_t rf_begin = signals.size();
    std::size_t rf_end = 0;
    bool str_overflow = false;
    bool att_overflow = false;

    for (std::size_t si = 0; si < signals.size(); ++si) {
        const auto& sig = signals[si];
        if (sig.category == signal_cat::kPlasticStraight) {
            if (sig.detector_id >= 0 && sig.detector_id < 6) {
                const auto p = static_cast<std::size_t>(sig.detector_id / 2);
                const auto s = static_cast<std::size_t>(sig.detector_id % 2);
                const std::size_t c = str_cnt[p][s];
                if (c < kPlaCap) {
                    str_hits[p][s][c] = HitTQ{sig.time_ns, sig.tot_ns};
                    str_cnt[p][s] = c + 1;
                } else {
                    str_overflow = true;
                }
            }
        } else if (sig.category == signal_cat::kPlasticAttenuated) {
            if (sig.detector_id >= 0 && sig.detector_id < 6) {
                const auto p = static_cast<std::size_t>(sig.detector_id / 2);
                const auto s = static_cast<std::size_t>(sig.detector_id % 2);
                const std::size_t c = att_cnt[p][s];
                if (c < kPlaCap) {
                    att_hits[p][s][c] = HitTQ{sig.time_ns, sig.tot_ns};
                    att_cnt[p][s] = c + 1;
                } else {
                    att_overflow = true;
                }
            }
        } else if (sig.category == signal_cat::kRf) {
            if (rf_cnt == 0) rf_begin = si;
            rf_end = si + 1;
            ++rf_cnt;
        }
    }

    constexpr std::uint64_t kMaxInt32 =
        static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max());

    auto pair_group_fallback = [&](std::uint16_t cat,
                                   std::array<std::int32_t, 3>& npair,
                                   std::array<double, 3>& tot_geo,
                                   std::array<double, 3>* tdiff,
                                   std::array<double, 3>* tave) {
        for (int i = 0; i < 3; ++i) {
            const int left_id = 2 * i;
            const int right_id = 2 * i + 1;
            std::uint64_t pairs = 0;
            double first_lt = 0.0, first_rt = 0.0;
            double first_lq = 0.0, first_rq = 0.0;
            for (const auto& l : signals) {
                if (l.category != cat || l.detector_id != left_id) continue;
                for (const auto& r : signals) {
                    if (r.category != cat || r.detector_id != right_id) continue;
                    if (std::abs(l.time_ns - r.time_ns) <= win) {
                        if (pairs == 0) {
                            first_lt = l.time_ns;
                            first_rt = r.time_ns;
                            first_lq = l.tot_ns;
                            first_rq = r.tot_ns;
                        }
                        if (pairs < kMaxInt32) ++pairs;
                    }
                }
            }
            const auto idx = static_cast<std::size_t>(i);
            npair[idx] = static_cast<std::int32_t>(pairs);
            if (pairs == 1) {
                if (first_lq >= 0.0 && first_rq >= 0.0 &&
                    std::isfinite(first_lq) && std::isfinite(first_rq)) {
                    tot_geo[idx] = std::sqrt(first_lq * first_rq);
                }
                if (tdiff) (*tdiff)[idx] = first_lt - first_rt;
                if (tave) (*tave)[idx] = 0.5 * (first_lt + first_rt);
            }
        }
    };

    auto pair_group_bucketed = [&](const std::array<std::array<std::array<HitTQ, kPlaCap>, 2>, 3>& hits,
                                   const std::array<std::array<std::size_t, 2>, 3>& cnt,
                                   std::array<std::int32_t, 3>& npair,
                                   std::array<double, 3>& tot_geo,
                                   std::array<double, 3>* tdiff,
                                   std::array<double, 3>* tave) {
        for (std::size_t i = 0; i < 3; ++i) {
            const std::size_t nl = cnt[i][0];
            const std::size_t nr = cnt[i][1];
            if (nl == 0 || nr == 0) continue;
            std::uint64_t pairs = 0;
            double first_lt = 0.0, first_rt = 0.0;
            double first_lq = 0.0, first_rq = 0.0;
            for (std::size_t li = 0; li < nl; ++li) {
                const auto& l = hits[i][0][li];
                for (std::size_t ri = 0; ri < nr; ++ri) {
                    const auto& r = hits[i][1][ri];
                    if (std::abs(l.t - r.t) <= win) {
                        if (pairs == 0) {
                            first_lt = l.t;
                            first_rt = r.t;
                            first_lq = l.q;
                            first_rq = r.q;
                        }
                        if (pairs < kMaxInt32) ++pairs;
                    }
                }
            }
            npair[i] = static_cast<std::int32_t>(pairs);
            if (pairs == 1) {
                if (first_lq >= 0.0 && first_rq >= 0.0 &&
                    std::isfinite(first_lq) && std::isfinite(first_rq)) {
                    tot_geo[i] = std::sqrt(first_lq * first_rq);
                }
                if (tdiff) (*tdiff)[i] = first_lt - first_rt;
                if (tave) (*tave)[i] = 0.5 * (first_lt + first_rt);
            }
        }
    };

    std::array<double, 3> str_tave{
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::quiet_NaN(),
    };
    if (!str_overflow) {
        pair_group_bucketed(str_hits, str_cnt, out.npair, out.tot_geo_ns, &out.tdiff_ns, &str_tave);
    } else {
        pair_group_fallback(signal_cat::kPlasticStraight, out.npair, out.tot_geo_ns, &out.tdiff_ns, &str_tave);
    }
    if (!att_overflow) {
        pair_group_bucketed(att_hits, att_cnt, out.att_npair, out.att_tot_geo_ns, nullptr, nullptr);
    } else {
        pair_group_fallback(signal_cat::kPlasticAttenuated, out.att_npair, out.att_tot_geo_ns, nullptr, nullptr);
    }

    if (!calib.rf_enabled) {
        out.rf_nhit = 0;
        return out;
    }

    out.rf_nhit = static_cast<std::int32_t>(std::min<std::uint64_t>(rf_cnt, kMaxInt32));
    if (rf_cnt < 1) return out;

    // Reuse O(1) straight plastic pair when pl_ref is a standard adjacent pair (0/1, 2/3, 4/5).
    std::uint64_t ref_pairs = 0;
    double t_ref = std::numeric_limits<double>::quiet_NaN();
    if ((calib.pl_ref_left_id == 0 && calib.pl_ref_right_id == 1) ||
        (calib.pl_ref_left_id == 2 && calib.pl_ref_right_id == 3) ||
        (calib.pl_ref_left_id == 4 && calib.pl_ref_right_id == 5)) {
        const auto idx = static_cast<std::size_t>(calib.pl_ref_left_id / 2);
        ref_pairs = static_cast<std::uint64_t>(out.npair[idx]);
        t_ref = str_tave[idx];
    } else {
        for (const auto& l : signals) {
            if (l.category != signal_cat::kPlasticStraight || l.detector_id != calib.pl_ref_left_id) continue;
            for (const auto& r : signals) {
                if (r.category != signal_cat::kPlasticStraight || r.detector_id != calib.pl_ref_right_id) continue;
                if (std::abs(l.time_ns - r.time_ns) <= win) {
                    if (ref_pairs == 0) t_ref = 0.5 * (l.time_ns + r.time_ns);
                    if (ref_pairs < kMaxInt32) ++ref_pairs;
                    if (ref_pairs >= 2) break;
                }
            }
            if (ref_pairs >= 2) break;
        }
    }
    if (ref_pairs != 1 || !std::isfinite(t_ref)) return out;

    bool has_rf = false;
    double best_abs = 0.0;
    double best_dt = 0.0;
    auto consider_rf = [&](double rt) {
        const double dt = rt - t_ref;
        if (!std::isfinite(dt)) return;
        const double adt = std::abs(dt);
        if (!has_rf || adt < best_abs || (adt == best_abs && dt >= 0.0 && best_dt < 0.0)) {
            has_rf = true;
            best_abs = adt;
            best_dt = dt;
        }
    };
    for (std::size_t i = rf_begin; i < rf_end; ++i) {
        if (signals[i].category == signal_cat::kRf) consider_rf(signals[i].time_ns);
    }
    if (has_rf) {
        out.rf_time_ns = best_dt;
    }
    return out;
}

GR_DETAIL_DEF void clusterize_plane(std::uint8_t plane,
                                    Span<const PlaneHit> plane_hits,
                                    const PipelineOptions& opts,
                                    std::vector<Cluster>& out_clusters,
                                    std::vector<ClusterMember>& out_members,
                                    std::uint32_t member_base_offset) {
    if (plane_hits.empty()) return;
    bool one_ref = true;
    const double ref0 = plane_hits[0].reference_ns;
    for (std::size_t i = 1; i < plane_hits.size(); ++i) {
        if (plane_hits[i].reference_ns != ref0) {
            one_ref = false;
            break;
        }
    }
    detail::pipeline::ClusterScratch cs;
    detail::pipeline::clusterize_plane_scratch(plane, plane_hits, opts, cs, one_ref);
    for (const auto& tc : cs.clusters) {
        const auto local_cluster_idx = static_cast<std::int32_t>(out_clusters.size());
        const auto m_begin = member_base_offset + static_cast<std::uint32_t>(out_members.size());
        for (std::size_t mi = 0; mi < tc.num_members; ++mi) {
            auto m = tc.members[mi];
            m.cluster_index = local_cluster_idx;
            out_members.push_back(m);
        }
        const auto m_end = member_base_offset + static_cast<std::uint32_t>(out_members.size());
        out_clusters.push_back(Cluster{plane, tc.pos_wire, tc.angle, tc.reference_ns, m_begin, m_end});
    }
}

GR_DETAIL_DEF Track build_focal_track(const std::array<const Cluster*, 4>& cs,
                                      const std::array<std::uint8_t, 4>& labels,
                                      const std::array<std::int32_t, 4>& c_indices,
                                      const DetectorCalib& calib,
                                      const PipelineOptions& opts) {
    const auto& geom = calib.geometry;
    if (!geom.valid) {
        throw std::invalid_argument(
            "build_focal_track requires valid detector geometry (geometry.yaml + plane.yaml)");
    }
    if (!std::isfinite(geom.beam_tilt_deg)) {
        throw std::invalid_argument("build_focal_track requires finite geometry.beam_tilt_deg");
    }
    bool in_plane_bounds = true;
    std::array<double, 4> pos{};
    for (std::size_t k = 0; k < 4; ++k) {
        const auto& p = geom.planes[k];
        if (cs[k] == nullptr || !std::isfinite(cs[k]->pos_wire)) {
            in_plane_bounds = false;
            pos[k] = std::numeric_limits<double>::quiet_NaN();
        } else {
            const double pw = cs[k]->pos_wire;
            if (p.nwire > 0 && (pw < -0.5 || pw > static_cast<double>(p.nwire) - 0.5)) {
                in_plane_bounds = false;
            }
            pos[k] = (pw - p.center_wire) * p.pitch_mm + p.offset_mm;
        }
    }

    double x = 0.0, y = 0.0, ax = 0.0, by = 0.0;
    for (std::size_t j = 0; j < 4; ++j) {
        x += geom.inv_matrix[0][j] * pos[j];
        y += geom.inv_matrix[1][j] * pos[j];
        ax += geom.inv_matrix[2][j] * pos[j];
        by += geom.inv_matrix[3][j] * pos[j];
    }

    double ssr = 0.0;
    for (std::size_t k = 0; k < 4; ++k) {
        const auto& p = geom.planes[k];
        const double diff = pos[k] - p.cos_angle * (x + ax * p.z_mm) - p.sin_angle * (y + by * p.z_mm);
        ssr += diff * diff;
    }

    double sine = geom.beam_tilt_sin;
    double cosine = geom.beam_tilt_cos;
    if (geom.cached_beam_tilt_deg != geom.beam_tilt_deg) {
        const double tilt_rad = geom.beam_tilt_deg * detail_math::kDegToRad;
        sine = std::sin(tilt_rad);
        cosine = std::cos(tilt_rad);
    }
    const double zd = cosine - ax * sine;

    Track trk{};
    trk.x_mm = x;
    trk.y_mm = y;
    trk.ssr = ssr; // Unclamped true sum of squared residuals
    trk.reference_ns = cs[0] ? cs[0]->reference_ns : std::numeric_limits<double>::quiet_NaN();
    for (std::size_t k = 0; k < 4; ++k) {
        trk.cluster_pos_wire[k] = cs[k] ? cs[k]->pos_wire : std::numeric_limits<double>::quiet_NaN();
    }
    trk.source_planes = labels;
    trk.cluster_indices = c_indices;
    trk.plane_mask = 0;
    for (std::uint8_t lbl : labels) trk.plane_mask |= static_cast<std::uint8_t>(1u << lbl);

    bool finite_ok = std::isfinite(x) && std::isfinite(y) &&
                     std::isfinite(ax) && std::isfinite(by) &&
                     std::isfinite(ssr) && std::isfinite(zd) &&
                     std::abs(zd) > 1e-12;
    if (finite_ok) {
        const double a_slope = (ax * cosine + sine) / zd;
        const double b_slope = by / zd;
        if (std::isfinite(a_slope) && std::isfinite(b_slope)) {
            trk.a_slope = a_slope;
            trk.b_slope = b_slope;
        } else {
            finite_ok = false;
        }
    }
    if (!finite_ok) {
        const double nan = std::numeric_limits<double>::quiet_NaN();
        trk.a_slope = nan;
        trk.b_slope = nan;
        trk.track_id = -1;
    } else {
        trk.track_id = (in_plane_bounds && ssr < opts.track_max_ssr) ? 1 : -1;
    }

    const double disp = calib.kinematics.focal_dispersion_mm_per_pct;
    if (std::isfinite(x) && disp != 0.0 && std::isfinite(disp)) {
        const double delta_pct = x / disp;
        trk.delta_percent = delta_pct;
        if (calib.kinematics.central_momentum_mev_c > 0.0 && std::isfinite(delta_pct)) {
            const double p = calib.kinematics.central_momentum_mev_c * (1.0 + delta_pct / 100.0);
            trk.momentum_mev_c = p;
            trk.kinetic_energy_mev = std::hypot(p, calib.kinematics.particle_mass_mev) -
                                     calib.kinematics.particle_mass_mev;
        }
    }
    return trk;
}

struct GrPipelineSession::Scratch {
    std::array<std::vector<detail::pipeline::WorkSignal>, 4> groups;
    std::vector<detail::pipeline::WorkSignal> sort_buf;
    std::vector<int> rank_order;
    std::vector<std::uint8_t> seen_id;
    std::array<std::vector<PlaneHit>, 4> ev_planes;
    std::vector<double> references;
    detail::pipeline::ClusterScratch cluster_scratch;
    std::array<std::vector<std::pair<std::int32_t, Cluster>>, 4> ev_clusters_by_plane;

    struct SeedItem {
        std::uint8_t plane{0};
        std::int32_t cluster_idx{0};
        Cluster cluster{};
    };
    struct SeedGroup {
        std::array<SeedItem, 4> items{};
        std::size_t count{0};
        bool ambiguous{false};
    };
    std::vector<SeedGroup> seeds;
    std::vector<std::size_t> candidates;
};

GR_DETAIL_DEF GrPipelineSession::GrPipelineSession(const DetectorCalib& calib, PipelineOptions opts)
    : calib_(calib),
      opts_(std::move(opts)),
      scratch_(std::make_shared<Scratch>()) {
    validate_pipeline_dependencies(opts_);
    if (opts_.enable_tracking && !calib_.geometry.valid) {
        throw std::invalid_argument(
            "GrPipelineSession tracking requires valid detector geometry (geometry.yaml + plane.yaml)");
    }
    if (opts_.enable_time_calibration && !detail::calib::valid_vdc_offsets(calib_.plane_wire_starts)) {
        throw std::invalid_argument("GrPipelineSession requires valid plane_wire_starts (vdc_id_offsets)");
    }
    provenance_.calib_id = calib_.calib_id;
    focal_x_spectrum_.reset(opts_.hist.focal_x_mm);

    std::size_t max_id_cap = 800;
    for (int m : calib_.max_logical_id_by_group) {
        if (m >= 0 && static_cast<std::size_t>(m + 1) > max_id_cap) {
            max_id_cap = static_cast<std::size_t>(m + 1);
        }
    }
    for (const auto& ac : calib_.affine_calib) {
        if (ac.size() > max_id_cap) max_id_cap = ac.size();
    }
    scratch_->rank_order.assign(max_id_cap, 0);
    scratch_->seen_id.assign(max_id_cap, 0);

    std::array<int, 4> first_id{{-1, -1, -1, -1}};
    std::array<bool, 4> multi_id{{false, false, false, false}};
    for (const auto& row : calib_.fem_channels) {
        for (const auto& entry : row) {
            if (entry.group < 0 || entry.group >= 4) continue;
            const auto gi = static_cast<std::size_t>(entry.group);
            if (first_id[gi] < 0) {
                first_id[gi] = entry.logical_id;
            } else if (first_id[gi] != entry.logical_id) {
                multi_id[gi] = true;
            }
        }
    }
    for (std::size_t g = 0; g < 4; ++g) {
        group_single_id_[g] = !multi_id[g];
    }
}

GR_DETAIL_DEF void GrPipelineSession::reset_batch_accumulators() {
    provenance_.run = 0;
    provenance_.start_unixtime = 0;
    provenance_.run_comment.clear();
    provenance_.source_identifier.clear();
    provenance_.has_unverified_wiring = false;
    provenance_.run_mismatch_overridden = false;
    provenance_.stats = ReconStats{};
    focal_x_spectrum_.zero();
}

GR_DETAIL_DEF void GrPipelineSession::verify_batch_runs(const EventBatch& batch) {
    auto check_one = [&](std::uint64_t r) {
        if (r == 0) return;
        if (provenance_.run == 0) provenance_.run = r;
        if (!calib_.is_run_applicable(r)) {
            if (!opts_.allow_run_mismatch) {
                throw std::runtime_error(
                    "run number mismatch: input run " + std::to_string(r) +
                    " is outside calibration '" + calib_.calib_id + "' applicable_runs [" +
                    calib_.applicable_runs_string() + "]");
            }
            provenance_.run_mismatch_overridden = true;
        }
    };
    if (batch.provenance.run != 0) check_one(batch.provenance.run);
    for (std::uint64_t r : batch.run) check_one(r);
}

GR_DETAIL_DEF void GrPipelineSession::process_batch(EventBatch& batch) {
    verify_batch_runs(batch);
    if (batch.provenance.start_unixtime != 0 && provenance_.start_unixtime == 0) {
        provenance_.start_unixtime = batch.provenance.start_unixtime;
    }
    if (!batch.provenance.run_comment.empty() && provenance_.run_comment.empty()) {
        provenance_.run_comment = batch.provenance.run_comment;
    }
    if (!batch.provenance.source_identifier.empty()) {
        provenance_.source_identifier = batch.provenance.source_identifier;
    }

    const std::size_t nev = batch.num_events();
    apply_fem_quality(batch, &calib_);

    const bool from_precalibrated_signals =
        !batch.signals.empty() &&
        batch.signal_offsets.size() == nev + 1 &&
        batch.raw_hits.empty();

    std::vector<CalibratedSignal> pre_sigs;
    std::vector<std::size_t> pre_sig_offs;
    if (from_precalibrated_signals) {
        pre_sigs = std::move(batch.signals);
        pre_sig_offs = std::move(batch.signal_offsets);
    }

    batch.signals.clear();
    batch.plane_hits.clear();
    batch.clusters.clear();
    batch.cluster_members.clear();
    batch.tracks.clear();

    batch.signal_offsets.assign(1, 0);
    batch.plane_hit_offsets.assign(1, 0);
    batch.cluster_offsets.assign(1, 0);
    batch.member_offsets.assign(1, 0);
    batch.track_offsets.assign(1, 0);
    batch.signal_offsets.reserve(nev + 1);
    batch.plane_hit_offsets.reserve(nev + 1);
    batch.cluster_offsets.reserve(nev + 1);
    batch.member_offsets.reserve(nev + 1);
    batch.track_offsets.reserve(nev + 1);

    auto& st = provenance_.stats;
    st.input_events += nev;
    st.total_raw_hits += batch.raw_hits.size();

    auto& sc = *scratch_;
    auto& groups = sc.groups;
    auto& rank_order = sc.rank_order;
    auto& seen_id = sc.seen_id;
    auto& ev_planes = sc.ev_planes;
    auto& references = sc.references;
    auto& ev_clusters_by_plane = sc.ev_clusters_by_plane;

    const bool prune_unused_groups = opts_.prune.prune_signals && !from_precalibrated_signals;
    std::size_t logical_signal_count = 0;

    auto calibrate_group = [&](int g) {
        auto& vec = groups[static_cast<std::size_t>(g)];
        if (vec.empty()) return;
        if (vec.size() > 1 && !group_single_id_[static_cast<std::size_t>(g)]) {
            int rank = 0;
            int previous = -1;
            bool unordered = false;
            int touched[64];
            int n_touched = 0;
            bool touched_overflow = false;
            for (const auto& h : vec) {
                const auto uid = static_cast<std::size_t>(h.id);
                if (uid >= seen_id.size()) {
                    seen_id.resize(uid + 1, 0);
                    rank_order.resize(uid + 1, 0);
                }
                if (!seen_id[uid]) {
                    seen_id[uid] = 1;
                    rank_order[uid] = rank++;
                    if (n_touched < 64) {
                        touched[n_touched++] = h.id;
                    } else {
                        touched_overflow = true;
                    }
                }
                unordered |= (rank_order[uid] < previous);
                previous = rank_order[uid];
            }
            if (unordered) {
                detail::pipeline::stable_order(vec, sc.sort_buf, [&](const auto& l, const auto& r) {
                    return rank_order[static_cast<std::size_t>(l.id)] <
                           rank_order[static_cast<std::size_t>(r.id)];
                });
            }
            if (!touched_overflow) {
                for (int ti = 0; ti < n_touched; ++ti) {
                    seen_id[static_cast<std::size_t>(touched[ti])] = 0;
                }
            } else {
                for (const auto& h : vec) seen_id[static_cast<std::size_t>(h.id)] = 0;
            }
        }
        if (!opts_.enable_time_calibration) return;
        const auto by_time = [](const detail::pipeline::WorkSignal& l,
                                const detail::pipeline::WorkSignal& r) { return l.t < r.t; };
        if (vec.size() > 1 && !std::is_sorted(vec.begin(), vec.end(), by_time)) {
            detail::pipeline::stable_order(vec, sc.sort_buf, by_time);
        }
        const auto& cal = calib_.affine_calib[static_cast<std::size_t>(g)];
        for (auto& h : vec) {
            const auto& aff = cal[static_cast<std::size_t>(h.id)];
            h.t = aff.apply(h.t + 0.5);
            h.q = aff.apply(h.q + 0.5);
        }
    };

    for (std::size_t ev = 0; ev < nev; ++ev) {
        if ((batch.status_flags[ev] & event_status::kEmptyObservation) != 0) st.empty_raw_events += 1;
        if ((batch.status_flags[ev] & event_status::kTriggerUnmatched) == 0 && batch.has_trigger[ev]) {
            st.trigger_matched_events += 1;
            if ((batch.status_flags[ev] & event_status::kWindowBoundaryCrossed) == 0) {
                st.window_complete_events += 1;
            }
        }

        if (!opts_.enable_mapping) {
            batch.signal_offsets.push_back(batch.signals.size());
            batch.plane_hit_offsets.push_back(batch.plane_hits.size());
            batch.cluster_offsets.push_back(batch.clusters.size());
            batch.member_offsets.push_back(batch.cluster_members.size());
            batch.track_offsets.push_back(batch.tracks.size());
            continue;
        }

        for (auto& g : groups) g.clear();
        std::size_t skipped_pla_att = 0;
        std::size_t skipped_rf = 0;

        if (from_precalibrated_signals) {
            for (std::size_t si = pre_sig_offs[ev]; si < pre_sig_offs[ev + 1]; ++si) {
                const auto& ps = pre_sigs[si];
                int gidx = -1;
                if (ps.category == signal_cat::kPlasticStraight) gidx = static_cast<int>(SignalGroup::PlasticStraight);
                else if (ps.category == signal_cat::kPlasticAttenuated) gidx = static_cast<int>(SignalGroup::PlasticAttenuated);
                else if (ps.category == signal_cat::kVdc) gidx = static_cast<int>(SignalGroup::VdcChamber);
                else if (ps.category == signal_cat::kRf) gidx = static_cast<int>(SignalGroup::Rf);
                if (gidx < 0 || (ps.category == signal_cat::kRf && !calib_.rf_enabled)) continue;
                groups[static_cast<std::size_t>(gidx)].push_back(detail::pipeline::WorkSignal{
                    static_cast<int>(ps.detector_id),
                    ps.time_ns,
                    ps.tot_ns,
                    ps.raw_hit_offset});
            }
        } else {
            const std::size_t raw_base = batch.raw_hit_offsets[ev];
            const auto raw_span = batch.event_raw_hits(ev);
            std::uint32_t last_fem_id = 0;
            bool has_last_fem = false;
            const std::array<ChannelMapEntry, 256>* last_fem_row = nullptr;
            for (std::size_t i = 0; i < raw_span.size(); ++i) {
                const RawHit& rh = raw_span[i];
                if (rh.word_tag != 0x0b || !rh.has_tot || rh.channel >= 256u) continue;
                if (!has_last_fem || rh.fem_id != last_fem_id) {
                    last_fem_id = rh.fem_id;
                    has_last_fem = true;
                    const int fslot = calib_.lookup_exact_fem_slot(rh.fem_id);
                    last_fem_row = (fslot >= 0 && static_cast<std::size_t>(fslot) < calib_.fem_channels.size())
                                       ? &calib_.fem_channels[static_cast<std::size_t>(fslot)]
                                       : nullptr;
                }
                if (!last_fem_row) continue;
                const auto& entry = (*last_fem_row)[rh.channel];
                if (entry.group < 0) continue;
                if (prune_unused_groups) {
                    if (entry.group == static_cast<int>(SignalGroup::PlasticAttenuated)) {
                        ++skipped_pla_att;
                        continue;
                    }
                    if (entry.group == static_cast<int>(SignalGroup::Rf)) {
                        ++skipped_rf;
                        continue;
                    }
                }
                groups[static_cast<std::size_t>(entry.group)].push_back(detail::pipeline::WorkSignal{
                    entry.logical_id,
                    static_cast<double>(rh.raw_tdc),
                    static_cast<double>(rh.raw_tot),
                    static_cast<std::uint32_t>(raw_base + i)});
            }

            calibrate_group(static_cast<int>(SignalGroup::PlasticStraight));
            if (!prune_unused_groups) {
                calibrate_group(static_cast<int>(SignalGroup::PlasticAttenuated));
            }
            calibrate_group(static_cast<int>(SignalGroup::VdcChamber));
        }

        for (auto& ep : ev_planes) ep.clear();
        references.clear();

        if (opts_.enable_time_calibration) {
            constexpr std::size_t kMaxReferencesPerEvent = 4096;
            constexpr std::size_t kMaxPlaneHitsPerEvent = 16384;

            const auto& pl_str = groups[static_cast<std::size_t>(SignalGroup::PlasticStraight)];
            for (const auto& l : pl_str) {
                if (l.id != calib_.pl_ref_left_id) continue;
                for (const auto& r : pl_str) {
                    if (r.id == calib_.pl_ref_right_id && std::abs(l.t - r.t) <= calib_.pl_coincidence_ns) {
                        if (references.size() >= kMaxReferencesPerEvent) {
                            throw std::runtime_error(
                                "event " + std::to_string(batch.event_index[ev]) +
                                " exceeds kMaxReferencesPerEvent (" +
                                std::to_string(kMaxReferencesPerEvent) + ")");
                        }
                        references.push_back((l.t + r.t) * 0.5);
                    }
                }
            }
            batch.reference_count[ev] = static_cast<std::uint32_t>(references.size());
            if (references.empty()) {
                batch.status_flags[ev] |= event_status::kNoReferenceTime;
                st.no_reference_events += 1;
            } else if (references.size() == 1) {
                st.unique_reference_events += 1;
            } else {
                batch.status_flags[ev] |= event_status::kMultipleReferenceTimes;
                st.multi_reference_events += 1;
            }

            const std::size_t vdc_sig_base =
                (opts_.prune.prune_signals ? logical_signal_count : batch.signals.size()) +
                groups[static_cast<std::size_t>(SignalGroup::PlasticStraight)].size() +
                (prune_unused_groups
                     ? skipped_pla_att
                     : groups[static_cast<std::size_t>(SignalGroup::PlasticAttenuated)].size());

            const auto& vdc_hits = groups[static_cast<std::size_t>(SignalGroup::VdcChamber)];
            const auto& starts = calib_.plane_wire_starts;

            for (std::size_t hi = 0; hi < vdc_hits.size(); ++hi) {
                const auto& h = vdc_hits[hi];
                for (double ref_t : references) {
                    const double dt = h.t - ref_t;
                    if (!(dt > calib_.vdc_dt_min_ns && dt < calib_.vdc_dt_max_ns)) continue;

                    std::size_t p = 0;
                    if (h.id >= starts[3]) p = 3;
                    else if (h.id >= starts[2]) p = 2;
                    else if (h.id >= starts[1]) p = 1;
                    double len_mm = std::numeric_limits<double>::quiet_NaN();
                    std::uint8_t pflags = plane_hit_flag::kNone;

                    if (opts_.enable_drift_calibration) {
                        const auto& table = calib_.drift_tables[p];
                        if (!table.time_ns.empty() && dt >= table.time_ns.front() && dt < table.time_ns.back()) {
                            const auto idx = table.upper_index(dt);
                            const double frac = (dt - table.time_ns[idx - 1]) /
                                                (table.time_ns[idx] - table.time_ns[idx - 1]);
                            len_mm = 10.0 * (table.length_cm[idx - 1] +
                                             (table.length_cm[idx] - table.length_cm[idx - 1]) * frac);
                        } else {
                            pflags |= plane_hit_flag::kOutOfXtRange;
                            batch.status_flags[ev] |= event_status::kOutOfRangeDrift;
                            st.out_of_range_drift_hits += 1;
                        }
                    }

                    // 0-based wire index within plane (X1/X2: 0..191, U1/U2: 0..207).
                    if (ev_planes[p].size() >= kMaxPlaneHitsPerEvent) {
                        throw std::runtime_error(
                            "event " + std::to_string(batch.event_index[ev]) +
                            " plane " + std::to_string(p) +
                            " exceeds kMaxPlaneHitsPerEvent (" +
                            std::to_string(kMaxPlaneHitsPerEvent) + ")");
                    }
                    ev_planes[p].push_back(PlaneHit{
                        static_cast<std::uint8_t>(p),
                        pflags,
                        static_cast<std::int16_t>(h.id - starts[p]),
                        dt,
                        h.q,
                        len_mm,
                        ref_t,
                        static_cast<std::uint32_t>(vdc_sig_base + hi),
                        0u});
                }
            }
        }

        if (!from_precalibrated_signals && !prune_unused_groups) {
            calibrate_group(static_cast<int>(SignalGroup::Rf));
        }

        if (opts_.prune.prune_signals) {
            const std::size_t ev_sig_count =
                groups[static_cast<std::size_t>(SignalGroup::PlasticStraight)].size() +
                (prune_unused_groups
                     ? skipped_pla_att
                     : groups[static_cast<std::size_t>(SignalGroup::PlasticAttenuated)].size()) +
                groups[static_cast<std::size_t>(SignalGroup::VdcChamber)].size() +
                (prune_unused_groups
                     ? skipped_rf
                     : groups[static_cast<std::size_t>(SignalGroup::Rf)].size());
            st.mapped_signals += ev_sig_count;
            logical_signal_count += ev_sig_count;
        } else {
            for (int g = 0; g < 4; ++g) {
                const std::uint16_t cat = group_category(static_cast<SignalGroup>(g));
                for (const auto& ws : groups[static_cast<std::size_t>(g)]) {
                    batch.signals.push_back(CalibratedSignal{
                        cat,
                        static_cast<std::int16_t>(ws.id),
                        ws.t,
                        ws.q,
                        ws.raw_hit_offset});
                    st.mapped_signals += 1;
                }
            }
        }
        batch.signal_offsets.push_back(batch.signals.size());

        for (std::size_t p = 0; p < 4; ++p) {
            auto index = batch.plane_hits.size() - batch.plane_hit_offsets.back();
            for (auto& hit : ev_planes[p]) hit.event_hit_index = static_cast<std::uint32_t>(index++);
            batch.plane_hits.insert(batch.plane_hits.end(), ev_planes[p].begin(), ev_planes[p].end());
            st.gated_plane_hits += ev_planes[p].size();
        }
        batch.plane_hit_offsets.push_back(batch.plane_hits.size());

        for (auto& ecp : ev_clusters_by_plane) ecp.clear();
        if (opts_.enable_clustering) {
            std::int32_t local_cluster_idx = 0;
            for (std::uint8_t p = 0; p < 4; ++p) {
                detail::pipeline::clusterize_plane_scratch(
                    p, ev_planes[p], opts_, sc.cluster_scratch, references.size() == 1);
                for (const auto& tc : sc.cluster_scratch.clusters) {
                    const auto m_begin = static_cast<std::uint32_t>(batch.cluster_members.size());
                    for (std::size_t mi = 0; mi < tc.num_members; ++mi) {
                        auto m = tc.members[mi];
                        m.cluster_index = local_cluster_idx;
                        batch.cluster_members.push_back(m);
                    }
                    const auto m_end = static_cast<std::uint32_t>(batch.cluster_members.size());
                    Cluster c{p, tc.pos_wire, tc.angle, tc.reference_ns, m_begin, m_end};
                    batch.clusters.push_back(c);
                    st.total_clusters += 1;
                    ev_clusters_by_plane[p].emplace_back(local_cluster_idx, c);
                    ++local_cluster_idx;
                }
            }
        }
        batch.cluster_offsets.push_back(batch.clusters.size());
        batch.member_offsets.push_back(batch.cluster_members.size());

        const std::size_t ev_track_begin = batch.tracks.size();
        if (opts_.enable_tracking && !ev_clusters_by_plane[0].empty()) {
            auto& seeds = sc.seeds;
            seeds.clear();
            if (seeds.capacity() < ev_clusters_by_plane[0].size()) {
                seeds.reserve(ev_clusters_by_plane[0].size());
            }
            for (const auto& [cidx, cl] : ev_clusters_by_plane[0]) {
                Scratch::SeedGroup sg{};
                sg.items[0] = Scratch::SeedItem{0, cidx, cl};
                sg.count = 1;
                sg.ambiguous = false;
                seeds.push_back(sg);
            }

            auto& candidates = sc.candidates;
            for (std::uint8_t p = 1; p < 4; ++p) {
                for (const auto& [cidx, cl] : ev_clusters_by_plane[p]) {
                    candidates.clear();
                    for (std::size_t si = 0; si < seeds.size(); ++si) {
                        if (std::abs(cl.reference_ns - seeds[si].items[0].cluster.reference_ns) <
                            opts_.track_seed_window_ns) {
                            candidates.push_back(si);
                        }
                    }
                    if (!candidates.empty()) {
                        auto& dst_seed = seeds[candidates[0]];
                        if (dst_seed.count < dst_seed.items.size()) {
                            dst_seed.items[dst_seed.count] = Scratch::SeedItem{p, cidx, cl};
                        }
                        ++dst_seed.count;
                        if (candidates.size() > 1) {
                            for (std::size_t ci : candidates) seeds[ci].ambiguous = true;
                        }
                    }
                }
            }

            for (std::size_t si = 0; si < seeds.size(); ++si) {
                const auto& grp = seeds[si];
                if (grp.count != 4) continue;

                const std::array<const Cluster*, 4> cptrs{{
                    &grp.items[0].cluster,
                    &grp.items[1].cluster,
                    &grp.items[2].cluster,
                    &grp.items[3].cluster}};
                const std::array<std::uint8_t, 4> labels{{
                    grp.items[0].plane,
                    grp.items[1].plane,
                    grp.items[2].plane,
                    grp.items[3].plane}};
                const std::array<std::int32_t, 4> cidxs{{
                    grp.items[0].cluster_idx,
                    grp.items[1].cluster_idx,
                    grp.items[2].cluster_idx,
                    grp.items[3].cluster_idx}};

                const bool distinct_ordered =
                    (labels[0] == 0 && labels[1] == 1 && labels[2] == 2 && labels[3] == 3);
                if (!distinct_ordered) {
                    st.rejected_non_unique_plane_tracks += 1;
                    continue;
                }
                if (grp.ambiguous) {
                    st.rejected_ambiguous_seed_tracks += 1;
                    batch.status_flags[ev] |= event_status::kAmbiguousTrackSeed;
                    continue;
                }
                if (opts_.require_complete_window_for_tracks && batch.trigger_window_flags[ev] != 0) {
                    continue;
                }

                Track trk = build_focal_track(cptrs, labels, cidxs, calib_, opts_);
                if (std::isfinite(trk.ssr) && trk.ssr < opts_.track_max_ssr && trk.track_id == -1) {
                    batch.status_flags[ev] |= event_status::kOutOfBoundsTrack;
                }
                batch.tracks.push_back(trk);
                st.reconstructed_tracks += 1;
            }

            const Span<const Track> ev_tracks(batch.tracks.data() + ev_track_begin,
                                              batch.tracks.size() - ev_track_begin);
            if (const Track* best = select_best_track(ev_tracks)) {
                st.good_fit_events += 1;
                if (opts_.enable_spectrum) {
                    if (detail::pipeline::fill_spectrum_bin(focal_x_spectrum_, *best, opts_)) {
                        st.focal_spectrum_entries += 1;
                    }
                }
            }
        }

        batch.track_offsets.push_back(batch.tracks.size());
    }

    // Apply output payload pruning AFTER all physics and reconstruction statistics have been updated.
    if (opts_.prune.prune_raw_hits) {
        batch.raw_hits.clear();
        batch.raw_hit_offsets.assign(nev + 1, 0);
    }
    if (opts_.prune.prune_signals) {
        batch.signals.clear();
        batch.signal_offsets.assign(nev + 1, 0);
    }
    if (opts_.prune.prune_plane_hits) {
        batch.plane_hits.clear();
        batch.plane_hit_offsets.assign(nev + 1, 0);
    }
    if (opts_.prune.prune_clusters) {
        batch.clusters.clear();
        batch.cluster_members.clear();
        batch.cluster_offsets.assign(nev + 1, 0);
        batch.member_offsets.assign(nev + 1, 0);
    }

    batch.provenance = provenance_;
    batch.focal_x_spectrum = focal_x_spectrum_;
}

GR_DETAIL_DEF StreamingRunResult run_streaming_pipeline(
    const std::filesystem::path& input_path,
    const DetectorCalib& calib,
    EventBuilderOptions builder_opts,
    const PipelineOptions& pipe_opts,
    std::size_t micro_batch_events,
    const std::function<void(const EventBatch&)>& on_micro_batch,
    bool allow_truncated_recovery) {
    const unsigned jobs = get_grd_jobs();
    if (jobs <= 1) {
        GrPipelineSession session(calib, pipe_opts);
        const auto decoded = stream_event_batches(
            input_path,
            [&](EventBatch& batch) {
                session.process_batch(batch);
                if (on_micro_batch) on_micro_batch(batch);
            },
            builder_opts,
            micro_batch_events,
            allow_truncated_recovery);

        StreamingRunResult res{};
        res.container = decoded.container;
        res.trigger_summary = decoded.trigger_summary;
        res.provenance = session.provenance();
        res.focal_x_spectrum = session.focal_x_spectrum();
        return res;
    }

    struct PipelineJob {
        EventBatch batch{};
        std::unique_ptr<GrPipelineSession> session{};
        void run() {
            session->process_batch(batch);
        }
    };

    detail::storage::OrderedChunks<PipelineJob> chunks(jobs);
    RunProvenance agg_prov{};
    agg_prov.calib_id = calib.calib_id;
    FocalSpectrum1D agg_spec(pipe_opts.hist.focal_x_mm);

    auto consume = [&](PipelineJob& job) {
        const auto& jp = job.session->provenance();
        if (agg_prov.run == 0 && jp.run != 0) agg_prov.run = jp.run;
        if (agg_prov.start_unixtime == 0 && jp.start_unixtime != 0) {
            agg_prov.start_unixtime = jp.start_unixtime;
        }
        if (agg_prov.run_comment.empty() && !jp.run_comment.empty()) {
            agg_prov.run_comment = jp.run_comment;
        }
        if (!jp.source_identifier.empty()) {
            agg_prov.source_identifier = jp.source_identifier;
        }
        agg_prov.has_unverified_wiring |= jp.has_unverified_wiring;
        agg_prov.run_mismatch_overridden |= jp.run_mismatch_overridden;

        auto& dst = agg_prov.stats;
        const auto& src = jp.stats;
        dst.input_events += src.input_events;
        dst.empty_raw_events += src.empty_raw_events;
        dst.trigger_matched_events += src.trigger_matched_events;
        dst.window_complete_events += src.window_complete_events;
        dst.unique_reference_events += src.unique_reference_events;
        dst.multi_reference_events += src.multi_reference_events;
        dst.no_reference_events += src.no_reference_events;
        dst.total_raw_hits += src.total_raw_hits;
        dst.mapped_signals += src.mapped_signals;
        dst.gated_plane_hits += src.gated_plane_hits;
        dst.out_of_range_drift_hits += src.out_of_range_drift_hits;
        dst.total_clusters += src.total_clusters;
        dst.reconstructed_tracks += src.reconstructed_tracks;
        dst.good_fit_events += src.good_fit_events;
        dst.rejected_non_unique_plane_tracks += src.rejected_non_unique_plane_tracks;
        dst.rejected_ambiguous_seed_tracks += src.rejected_ambiguous_seed_tracks;
        dst.focal_spectrum_entries += src.focal_spectrum_entries;

        agg_spec.add_from(job.session->focal_x_spectrum());

        if (on_micro_batch) {
            job.batch.provenance = agg_prov;
            job.batch.focal_x_spectrum = agg_spec;
            on_micro_batch(job.batch);
        }
    };

    const auto decoded = stream_event_batches(
        input_path,
        [&](EventBatch& incoming_batch) {
            chunks.push(
                [&](PipelineJob& job) {
                    if (!job.session) {
                        job.session = std::make_unique<GrPipelineSession>(calib, pipe_opts);
                    } else {
                        job.session->reset_batch_accumulators();
                    }
                    job.batch.clear_keep_capacity();
                    std::swap(job.batch, incoming_batch);
                },
                consume);
        },
        builder_opts,
        micro_batch_events,
        allow_truncated_recovery);
    chunks.finish(consume);

    StreamingRunResult res{};
    res.container = decoded.container;
    res.trigger_summary = decoded.trigger_summary;
    res.provenance = std::move(agg_prov);
    res.focal_x_spectrum = std::move(agg_spec);
    return res;
}

GR_DETAIL_DEF void run_gr_physics_pipeline(EventBatch& batch,
                                           const DetectorCalib& calib,
                                           const PipelineOptions& opts) {
    GrPipelineSession session(calib, opts);
    session.process_batch(batch);
}

} // namespace gr
