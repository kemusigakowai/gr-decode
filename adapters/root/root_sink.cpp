#include "gr/pipeline.hpp"
#include "gr/quality.hpp"
#include "gr/root_sink.hpp"

#include <Compression.h>
#include <TBranch.h>
#include <TDirectory.h>
#include <TFile.h>
#include <TH1D.h>
#include <TH1I.h>
#include <TH2I.h>
#include <TLeaf.h>
#include <TObjString.h>
#include <TTree.h>

#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace gr {
namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr std::uint64_t kMaxHistSuiteBytes = 512ULL * 1024 * 1024;
constexpr std::size_t kIntMax = static_cast<std::size_t>(std::numeric_limits<Int_t>::max());

std::size_t validated_hist_cells(const char* name, int nx, bool two_d, int ny,
                                 std::uint64_t* cumulative_bytes = nullptr) {
    const std::string label = name ? std::string(name) : std::string{};
    if (nx <= 0 || (two_d && ny <= 0)) {
        std::ostringstream msg;
        msg << "histogram '" << label << "' has invalid bin count (nx=" << nx;
        if (two_d) msg << ", ny=" << ny;
        msg << ")";
        throw std::invalid_argument(msg.str());
    }
    const std::size_t max_axis = kIntMax - 2;
    if (static_cast<std::size_t>(nx) > max_axis ||
        (two_d && static_cast<std::size_t>(ny) > max_axis)) {
        std::ostringstream msg;
        msg << "histogram '" << label << "' axis exceeds Int_t cell limit (nx=" << nx;
        if (two_d) msg << ", ny=" << ny;
        msg << ", max_cells=" << kIntMax << ")";
        throw std::invalid_argument(msg.str());
    }
    const std::size_t tx = static_cast<std::size_t>(nx) + 2;
    const std::size_t ty = two_d ? (static_cast<std::size_t>(ny) + 2) : 1;
    if (tx > kIntMax / ty) {
        const double req_mib =
            (static_cast<double>(tx) * static_cast<double>(ty) * static_cast<double>(sizeof(Int_t))) /
            (1024.0 * 1024.0);
        std::ostringstream msg;
        msg << std::fixed << std::setprecision(1)
            << "histogram '" << label << "' cell count overflows Int_t limit (nx=" << nx;
        if (two_d) msg << ", ny=" << ny;
        msg << ", requested=" << req_mib << " MiB)";
        throw std::invalid_argument(msg.str());
    }
    const std::size_t cells = tx * ty;
    if (static_cast<std::uint64_t>(cells) > kMaxHistSuiteBytes / sizeof(Int_t)) {
        const double req_mib =
            (static_cast<double>(cells) * static_cast<double>(sizeof(Int_t))) / (1024.0 * 1024.0);
        std::ostringstream msg;
        msg << std::fixed << std::setprecision(1)
            << "histogram '" << label << "' exceeds 512 MiB memory budget (nx=" << nx;
        if (two_d) msg << ", ny=" << ny;
        msg << ", requested=" << req_mib << " MiB)";
        throw std::invalid_argument(msg.str());
    }
    const std::uint64_t bytes = static_cast<std::uint64_t>(cells) * sizeof(Int_t);
    if (cumulative_bytes) {
        if (bytes > kMaxHistSuiteBytes - *cumulative_bytes) {
            const double req_mib = static_cast<double>(bytes) / (1024.0 * 1024.0);
            const double total_mib = static_cast<double>(*cumulative_bytes + bytes) / (1024.0 * 1024.0);
            std::ostringstream msg;
            msg << std::fixed << std::setprecision(1)
                << "histogram suite exceeds 512 MiB memory budget at '" << label << "' (nx=" << nx;
            if (two_d) msg << ", ny=" << ny;
            msg << ", requested=" << req_mib << " MiB, total=" << total_mib << " MiB)";
            throw std::invalid_argument(msg.str());
        }
        *cumulative_bytes += bytes;
    }
    return cells;
}

int checked_axis_nbins(const char* hist_name, const char* axis_label, std::size_t nbins) {
    if (nbins == 0 || nbins > kIntMax - 2) {
        std::ostringstream msg;
        msg << "histogram '" << (hist_name ? hist_name : "") << "' " << axis_label
            << " axis has invalid bin count (" << nbins << ")";
        throw std::invalid_argument(msg.str());
    }
    return static_cast<int>(nbins);
}

std::string escape_root_json(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '"' || c == '\\') out.push_back('\\');
        if (static_cast<unsigned char>(c) >= 32) out.push_back(c);
    }
    return out;
}

template <class T>
void ensure_branch_buffer(std::vector<T>& buf, std::size_t needed, TBranch* br) {
    if (needed > buf.capacity()) {
        buf.reserve(std::max<std::size_t>(needed * 2, 256));
        buf.resize(needed);
        if (br) br->SetAddress(buf.data());
    } else {
        buf.resize(needed);
    }
}

std::uint64_t extract_json_u64_field(const std::string& json, const std::string& key) {
    const std::string pat = "\"" + key + "\":";
    const auto p = json.find(pat);
    if (p == std::string::npos) return 0;
    std::size_t pos = p + pat.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
    std::uint64_t v = 0;
    bool any = false;
    while (pos < json.size() && json[pos] >= '0' && json[pos] <= '9') {
        v = v * 10 + static_cast<std::uint64_t>(json[pos] - '0');
        any = true;
        ++pos;
    }
    return any ? v : 0;
}

std::optional<bool> extract_json_bool_field(const std::string& json, const std::string& key) {
    const std::string pat = "\"" + key + "\":";
    const auto p = json.find(pat);
    if (p == std::string::npos) return std::nullopt;
    std::size_t pos = p + pat.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
    if (json.compare(pos, 4, "true") == 0) return true;
    if (json.compare(pos, 5, "false") == 0) return false;
    return std::nullopt;
}

std::string extract_json_string_field(const std::string& json, const std::string& key) {
    const std::string pat = "\"" + key + "\":\"";
    const auto p = json.find(pat);
    if (p == std::string::npos) return {};
    std::size_t pos = p + pat.size();
    std::string out;
    while (pos < json.size() && json[pos] != '"') {
        if (json[pos] == '\\' && pos + 1 < json.size()) {
            ++pos;
        }
        out.push_back(json[pos++]);
    }
    return out;
}

// Unit weights, fixed axes and detached integer histograms only. Entries
// include overflow; ROOT's default moments exclude the overflow/underflow bins.
struct FixedAxis {
    int n;
    double lo, hi;
    double bw, inv_bw;
    FixedAxis(int count, double min, double max)
        : n(count),
          lo(min),
          hi(max),
          bw((count > 0) ? (max - min) / static_cast<double>(count) : 0.0),
          inv_bw((bw > 0.0 && std::isfinite(bw)) ? (1.0 / bw) : 0.0) {}
    int bin(double value) const noexcept {
        if (value < lo) return 0;
        if (!(value < hi)) return n + 1; // includes NaN
        if (inv_bw == 0.0 || !std::isfinite(inv_bw)) {
            const int k = std::clamp(
                static_cast<int>((value - lo) / ((hi - lo) / static_cast<double>(n))),
                0, n - 1);
            return k + 1;
        }
        const double q = (value - lo) * inv_bw;
        int k = std::clamp(static_cast<int>(q), 0, n - 1);
        if (value < lo + static_cast<double>(k) * bw) {
            if (k > 0) --k;
        } else if (k + 1 < n && value >= lo + static_cast<double>(k + 1) * bw) {
            ++k;
        }
        return k + 1;
    }
};

template <bool Two>
struct FastHist {
    std::string name, title;
    FixedAxis x, y;
    std::vector<Int_t> bins;
    double entries{};
    Double_t stats[7]{};

    FastHist(const char* key, const char* label, int nx, double x0, double x1,
             int ny = 0, double y0 = 0, double y1 = 1)
        : name(key),
          title(label),
          x{nx, x0, x1},
          y{ny, y0, y1},
          bins(validated_hist_cells(key, nx, Two, ny)) {}

    void Fill(double a, double b = 0) noexcept {
        const int i = x.bin(a);
        const int j = Two ? y.bin(b) : 0;
        auto& v = bins[static_cast<std::size_t>(j) * (static_cast<std::size_t>(x.n) + 2) +
                       static_cast<std::size_t>(i)];
        if (v < INT_MAX) ++v;
        ++entries;
        if (i < 1 || i > x.n || (Two && (j < 1 || j > y.n))) return;
        ++stats[0];
        ++stats[1];
        stats[2] += a;
        stats[3] += a * a;
        if constexpr (Two) {
            stats[4] += b;
            stats[5] += b * b;
            stats[6] += a * b;
        }
    }

    // Fast paths for integer-centered axes with lo == -0.5, hi == n - 0.5
    void FillInt(int ix) noexcept {
        static_assert(!Two, "FillInt is for 1D histograms");
        const int i = (ix < 0) ? 0 : (ix >= x.n ? x.n + 1 : ix + 1);
        auto& v = bins[static_cast<std::size_t>(i)];
        if (v < INT_MAX) ++v;
        ++entries;
        if (i < 1 || i > x.n) return;
        const double a = static_cast<double>(ix);
        ++stats[0];
        ++stats[1];
        stats[2] += a;
        stats[3] += a * a;
    }

    void FillIntX(int ix, double b) noexcept {
        static_assert(Two, "FillIntX is for 2D histograms");
        const int i = (ix < 0) ? 0 : (ix >= x.n ? x.n + 1 : ix + 1);
        const int j = y.bin(b);
        auto& v = bins[static_cast<std::size_t>(j) * (static_cast<std::size_t>(x.n) + 2) +
                       static_cast<std::size_t>(i)];
        if (v < INT_MAX) ++v;
        ++entries;
        if (i < 1 || i > x.n || j < 1 || j > y.n) return;
        const double a = static_cast<double>(ix);
        ++stats[0];
        ++stats[1];
        stats[2] += a;
        stats[3] += a * a;
        stats[4] += b;
        stats[5] += b * b;
        stats[6] += a * b;
    }

    void FillInt2(int ix, int iy) noexcept {
        static_assert(Two, "FillInt2 is for 2D histograms");
        const int i = (ix < 0) ? 0 : (ix >= x.n ? x.n + 1 : ix + 1);
        const int j = (iy < 0) ? 0 : (iy >= y.n ? y.n + 1 : iy + 1);
        auto& v = bins[static_cast<std::size_t>(j) * (static_cast<std::size_t>(x.n) + 2) +
                       static_cast<std::size_t>(i)];
        if (v < INT_MAX) ++v;
        ++entries;
        if (i < 1 || i > x.n || j < 1 || j > y.n) return;
        const double a = static_cast<double>(ix);
        const double b = static_cast<double>(iy);
        ++stats[0];
        ++stats[1];
        stats[2] += a;
        stats[3] += a * a;
        stats[4] += b;
        stats[5] += b * b;
        stats[6] += a * b;
    }

    void write() {
        std::unique_ptr<TH1> h;
        Int_t* data = nullptr;
        if constexpr (Two) {
            auto hist = std::make_unique<TH2I>(name.c_str(), title.c_str(), x.n, x.lo, x.hi, y.n, y.lo, y.hi);
            data = hist->GetArray();
            h = std::move(hist);
        } else {
            auto hist = std::make_unique<TH1I>(name.c_str(), title.c_str(), x.n, x.lo, x.hi);
            data = hist->GetArray();
            h = std::move(hist);
        }
        h->SetDirectory(nullptr);
        if (bins.size() != static_cast<std::size_t>(h->GetNcells())) {
            throw std::runtime_error("invalid ROOT bin count");
        }
        std::memcpy(data, bins.data(), bins.size() * sizeof(Int_t));
        h->PutStats(stats);
        h->SetEntries(entries);
        if (h->Write() <= 0) throw std::runtime_error("failed writing histogram: " + name);
    }
};
using FastHist1I = FastHist<false>;
using FastHist2I = FastHist<true>;

std::unique_ptr<FastHist1I> make_th1i(const char* name, const char* title, const HistAxis& ax,
                                      std::uint64_t* budget_bytes = nullptr) {
    const int nx = checked_axis_nbins(name, "x", ax.nbins);
    (void)validated_hist_cells(name, nx, false, 0, budget_bytes);
    return std::make_unique<FastHist1I>(name, title, nx, ax.min, ax.max);
}

std::unique_ptr<FastHist1I> make_th1i(const char* name, const char* title, Int_t nbins, double lo, double hi,
                                      std::uint64_t* budget_bytes = nullptr) {
    (void)validated_hist_cells(name, nbins, false, 0, budget_bytes);
    return std::make_unique<FastHist1I>(name, title, nbins, lo, hi);
}

std::unique_ptr<FastHist2I> make_th2i(const char* name, const char* title, const HistAxis& ax, const HistAxis& ay,
                                      std::uint64_t* budget_bytes = nullptr) {
    const int nx = checked_axis_nbins(name, "x", ax.nbins);
    const int ny = checked_axis_nbins(name, "y", ay.nbins);
    (void)validated_hist_cells(name, nx, true, ny, budget_bytes);
    return std::make_unique<FastHist2I>(name, title, nx, ax.min, ax.max, ny, ay.min, ay.max);
}

std::unique_ptr<FastHist2I> make_th2i(const char* name, const char* title,
                                      Int_t nx, double xlo, double xhi, const HistAxis& ay,
                                      std::uint64_t* budget_bytes = nullptr) {
    const int ny = checked_axis_nbins(name, "y", ay.nbins);
    (void)validated_hist_cells(name, nx, true, ny, budget_bytes);
    return std::make_unique<FastHist2I>(name, title, nx, xlo, xhi, ny, ay.min, ay.max);
}

std::unique_ptr<FastHist2I> make_th2i(const char* name, const char* title,
                                      Int_t nx, double xlo, double xhi,
                                      Int_t ny, double ylo, double yhi,
                                      std::uint64_t* budget_bytes = nullptr) {
    (void)validated_hist_cells(name, nx, true, ny, budget_bytes);
    return std::make_unique<FastHist2I>(name, title, nx, xlo, xhi, ny, ylo, yhi);
}

template <bool Two>
void write_hist_to_dir(TDirectory* dir, FastHist<Two>* h) {
    if (!dir || !h) return;
    dir->cd();
    h->write();
}

// Streaming standard GR histogram suite written under `hist/` in unified `.root`.
// Uses 0-based wire IDs, angles in degrees [deg], representative `good_fit` tracks,
// and `rf_time` relative to the unique reference time.
struct GrHistSuite {
    struct PlaScintHists {
        bool active{false};
        std::unique_ptr<FastHist1I> t_l, t_r, t_ave, t_diff;
        std::unique_ptr<FastHist2I> t_lr;
        std::unique_ptr<FastHist1I> q_l, q_r, q_ave, q_diff;
        std::unique_ptr<FastHist2I> q_lr, x1_ql, x1_qr, x_qave;
    };

    struct PlaGroupHists {
        bool active{false};
        std::array<PlaScintHists, 3> ps{};
        std::unique_ptr<FastHist2I> de2_de1;
    };

    struct PlaHitTQ {
        double t{0.0};
        double q{0.0};
    };

    const DetectorCalib& calib;
    double y_proj_z_mm{0.0};
    bool has_pla_str{false};
    bool has_pla_att{false};
    bool has_rf{false};
    int de_rf_group{-1}; // 1 = pla_att (preferred), 0 = pla_str fallback

    // hist/vdc/
    std::unique_ptr<FastHist1I> wire_id;
    std::unique_ptr<FastHist2I> wire_time, wire_tot, wire_dt;
    std::array<std::unique_ptr<FastHist1I>, 4> mult_plane;
    std::unique_ptr<FastHist2I> id_x1_x2, qave_x1_x2, qave_u1_u2;
    std::unique_ptr<FastHist1I> h_x, h_y;
    std::unique_ptr<FastHist2I> h_x_thx, h_y_thy, h_xf_thx, h_yf_thy, h_y_thx, h_xy;

    // hist/pla_str/ and hist/pla_att/
    std::array<PlaGroupHists, 2> pla{};

    // hist/eff/
    bool has_eff{false};
    std::array<std::unique_ptr<FastHist1I>, 4> eff_plane;

    // hist/corr/
    std::unique_ptr<FastHist1I> rf_t;
    std::unique_ptr<FastHist2I> de1_rf, de2_rf;
    std::unique_ptr<FastHist2I> qu1_ps1;
    std::array<std::unique_ptr<FastHist2I>, 3> ps_l_x, ps_r_x, ps_x;
    std::unique_ptr<FastHist2I> pss1l_x, pss1r_x, pss1_x;

    // Reusable per-event scratch buffers (zero heap allocations in hot loop)
    std::array<std::array<std::array<std::vector<PlaHitTQ>, 2>, 3>, 2> pla_hits{};
    std::array<std::array<std::vector<double>, 3>, 2> coinc_qave{};
    std::vector<int> x1_wires;
    std::vector<int> x2_wires;

    std::uint64_t total_bin_bytes{0};

    GrHistSuite(const DetectorCalib& c, const PipelineOptions& popts)
        : calib(c), y_proj_z_mm(popts.y_proj_z_mm) {
        const HistConfig& hc = popts.hist;
        const HistAxis ax_dt =
            hc.vdc_dt_2d_ns.value_or(HistAxis{calib.vdc_dt_min_ns, calib.vdc_dt_max_ns, 200});
        auto make1 = [&](auto&&... args) {
            return make_th1i(std::forward<decltype(args)>(args)..., &total_bin_bytes);
        };
        auto make2 = [&](auto&&... args) {
            return make_th2i(std::forward<decltype(args)>(args)..., &total_bin_bytes);
        };

        std::array<int, 4> max_id = calib.max_logical_id_by_group;
        std::array<std::array<bool, 3>, 2> ps_mapped{};
        for (const auto& arr : calib.fem_channels) {
            for (const auto& entry : arr) {
                if (entry.group >= 0 && entry.group < 4 && entry.logical_id >= 0) {
                    if (entry.logical_id > max_id[static_cast<std::size_t>(entry.group)]) {
                        max_id[static_cast<std::size_t>(entry.group)] = entry.logical_id;
                    }
                    if ((entry.group == 0 || entry.group == 1) && entry.logical_id < 6) {
                        ps_mapped[static_cast<std::size_t>(entry.group)]
                                 [static_cast<std::size_t>(entry.logical_id / 2)] = true;
                    }
                }
            }
        }
        for (std::size_t g = 0; g < 2; ++g) {
            for (std::size_t k = 0; k < 3; ++k) {
                if (max_id[g] >= static_cast<int>(2 * k)) {
                    ps_mapped[g][k] = true;
                }
            }
        }

        has_pla_str = (max_id[static_cast<std::size_t>(SignalGroup::PlasticStraight)] >= 0);
        has_pla_att = (max_id[static_cast<std::size_t>(SignalGroup::PlasticAttenuated)] >= 0);
        has_rf = calib.rf_enabled && (max_id[static_cast<std::size_t>(SignalGroup::Rf)] >= 0);
        if (has_pla_att) de_rf_group = 1;
        else if (has_pla_str) de_rf_group = 0;

        // 1. hist/vdc/ (0-based wire IDs, angles in deg)
        wire_id = make1("wire_id", "VDC Wire ID;Wire ID;Counts", 800, -0.5, 799.5);
        wire_time = make2("wire_time", "VDC Wire ID vs Raw Time;Wire ID;Raw Time [ns]",
                          800, -0.5, 799.5, hc.vdc_raw_t_ns);
        wire_tot = make2("wire_tot", "VDC Wire ID vs ToT;Wire ID;ToT [ns]",
                         800, -0.5, 799.5, hc.vdc_q);
        wire_dt = make2("wire_dt", "VDC Wire ID vs Drift Time;Wire ID;Drift Time [ns]",
                        800, -0.5, 799.5, ax_dt);

        static constexpr std::array<const char*, 4> kPlaneNames{"x1", "u1", "x2", "u2"};
        static constexpr std::array<const char*, 4> kPlaneLabels{"X1", "U1", "X2", "U2"};
        for (std::size_t p = 0; p < 4; ++p) {
            const std::string mn = std::string("mult_") + kPlaneNames[p];
            const std::string mt = std::string("VDC ") + kPlaneLabels[p] + " Multiplicity;Multiplicity;Events";
            mult_plane[p] = make1(mn.c_str(), mt.c_str(), 20, -0.5, 19.5);
        }
        id_x1_x2 = make2("id_x1_x2", "VDC X1 vs X2 Wire ID;X1 Wire ID;X2 Wire ID",
                         192, -0.5, 191.5, 192, -0.5, 191.5);
        qave_x1_x2 = make2("qave_x1_x2", "VDC Mean ToT X1 vs X2;X1 Mean ToT [ns];X2 Mean ToT [ns]",
                           hc.vdc_q, hc.vdc_q);
        qave_u1_u2 = make2("qave_u1_u2", "VDC Mean ToT U1 vs U2;U1 Mean ToT [ns];U2 Mean ToT [ns]",
                           hc.vdc_q, hc.vdc_q);

        h_x = make1("x", "Focal-Plane X;X [mm];Counts", hc.focal_x_mm);
        h_y = make1("y", "Focal-Plane Y;Y [mm];Counts", hc.focal_y_mm);
        h_x_thx = make2("x_thx", "Focal-Plane #theta_{x} vs X;X [mm];#theta_{x} [deg]",
                        hc.focal_x_2d_mm, hc.focal_thx_deg);
        h_y_thy = make2("y_thy", "Focal-Plane #theta_{y} vs Y;Y [mm];#theta_{y} [deg]",
                        hc.focal_y_mm, hc.focal_thy_deg);
        h_xf_thx = make2("xf_thx", "Projected #theta_{x} vs X_{proj};X + Z*a [mm];#theta_{x} [deg]",
                         hc.focal_x_2d_mm, hc.focal_thx_deg);
        h_yf_thy = make2("yf_thy", "Projected #theta_{y} vs Y_{proj};Y + Z*b [mm];#theta_{y} [deg]",
                         hc.focal_y_mm, hc.focal_thy_deg);
        h_y_thx = make2("y_thx", "Focal-Plane Y vs #theta_{x};#theta_{x} [deg];Y [mm]",
                        hc.focal_thx_deg, hc.focal_y_mm);
        h_xy = make2("xy", "Focal-Plane Y vs X;X [mm];Y [mm]", hc.focal_x_2d_mm, hc.focal_y_mm);

        // 2. hist/pla_str/ and hist/pla_att/
        for (std::size_t g = 0; g < 2; ++g) {
            const bool active = (g == 0) ? has_pla_str : has_pla_att;
            if (!active) continue;
            pla[g].active = true;
            const char* glbl = (g == 0) ? "Straight" : "Attenuated";
            const HistAxis& ax_q = (g == 0) ? hc.pla_str_q : hc.pla_att_q;

            for (std::size_t k = 0; k < 3; ++k) {
                if (!ps_mapped[g][k]) continue;
                auto& s = pla[g].ps[k];
                s.active = true;
                const std::string pfx = std::string("Plastic ") + glbl + " PS" + std::to_string(k + 1) + " ";
                s.t_l = make1("t_l", (pfx + "Left Time;Time [ns];Counts").c_str(), hc.vdc_raw_t_ns);
                s.t_r = make1("t_r", (pfx + "Right Time;Time [ns];Counts").c_str(), hc.vdc_raw_t_ns);
                s.t_ave = make1("t_ave", (pfx + "Average Time;t_{ave} [ns];Counts").c_str(), hc.vdc_raw_t_ns);
                s.t_diff = make1("t_diff", (pfx + "Time Diff (L-R);t_{L} - t_{R} [ns];Counts").c_str(),
                                 hc.pla_tdiff_ns);
                s.t_lr = make2("t_lr", (pfx + "L vs R Time;t_{L} [ns];t_{R} [ns]").c_str(),
                               hc.vdc_raw_t_ns, hc.vdc_raw_t_ns);
                s.q_l = make1("q_l", (pfx + "Left Q;Q_{L};Counts").c_str(), ax_q);
                s.q_r = make1("q_r", (pfx + "Right Q;Q_{R};Counts").c_str(), ax_q);
                s.q_ave = make1("q_ave", (pfx + "Average Q;Q_{ave};Counts").c_str(), ax_q);
                s.q_diff = make1("q_diff", (pfx + "Q Diff (L-R);Q_{L} - Q_{R};Counts").c_str(), hc.pla_qdiff);
                s.q_lr = make2("q_lr", (pfx + "L vs R Q;Q_{L};Q_{R}").c_str(), ax_q, ax_q);
                s.x1_ql = make2("x1_ql", (pfx + "Left Q vs X1 Wire;X1 Wire ID;Q_{L}").c_str(),
                                192, -0.5, 191.5, ax_q);
                s.x1_qr = make2("x1_qr", (pfx + "Right Q vs X1 Wire;X1 Wire ID;Q_{R}").c_str(),
                                192, -0.5, 191.5, ax_q);
                s.x_qave = make2("x_qave", (pfx + "Q_{ave} vs X;X [mm];Q_{ave}").c_str(),
                                 hc.focal_x_2d_mm, ax_q);
            }
            if (ps_mapped[g][0] && ps_mapped[g][1]) {
                const std::string t = std::string("Plastic ") + glbl + " PS2 vs PS1 dE;PS1 Q_{ave};PS2 Q_{ave}";
                pla[g].de2_de1 = make2("de2_de1", t.c_str(), ax_q, ax_q);
            }
        }

        // 3. hist/eff/
        if (has_pla_str) {
            has_eff = true;
            for (std::size_t p = 0; p < 4; ++p) {
                const std::string en = std::string("eff_") + kPlaneNames[p];
                const std::string et = std::string("VDC ") + kPlaneLabels[p] +
                                       " Efficiency;Has >= 3 distinct wires;Unique reference events";
                eff_plane[p] = make1(en.c_str(), et.c_str(), 2, -0.5, 1.5);
            }
        }

        // 4. hist/corr/
        if (has_rf) {
            rf_t = make1("rf_t", "RF Timing (t_{RF} - t_{ref});t_{RF} - t_{ref} [ns];Counts", hc.rf_t_ns);
            if (de_rf_group >= 0) {
                const HistAxis& ax_de = (de_rf_group == 1) ? hc.pla_att_q : hc.pla_str_q;
                if (ps_mapped[static_cast<std::size_t>(de_rf_group)][0]) {
                    de1_rf = make2("de1_rf", "PS1 dE vs RF;t_{RF} - t_{ref} [ns];PS1 Q_{ave}",
                                   hc.rf_t_ns, ax_de);
                }
                if (ps_mapped[static_cast<std::size_t>(de_rf_group)][1]) {
                    de2_rf = make2("de2_rf", "PS2 dE vs RF;t_{RF} - t_{ref} [ns];PS2 Q_{ave}",
                                   hc.rf_t_ns, ax_de);
                }
            }
        }
        if (has_pla_att) {
            if (ps_mapped[1][0]) {
                qu1_ps1 = make2("qu1_ps1", "PS1 Q_{ave} vs VDC U1 Mean ToT;U1 Mean ToT [ns];PS1 Q_{ave}",
                                hc.vdc_q, hc.pla_att_q);
            }
            for (std::size_t k = 0; k < 3; ++k) {
                if (!ps_mapped[1][k]) continue;
                const std::string ks = std::to_string(k + 1);
                ps_l_x[k] = make2(("ps" + ks + "l_x").c_str(),
                                  ("PS" + ks + "L Q vs X;X [mm];Q_{L}").c_str(),
                                  hc.focal_x_2d_mm, hc.pla_att_q);
                ps_r_x[k] = make2(("ps" + ks + "r_x").c_str(),
                                  ("PS" + ks + "R Q vs X;X [mm];Q_{R}").c_str(),
                                  hc.focal_x_2d_mm, hc.pla_att_q);
                ps_x[k] = make2(("ps" + ks + "_x").c_str(),
                                ("PS" + ks + " Q_{ave} vs X;X [mm];Q_{ave}").c_str(),
                                hc.focal_x_2d_mm, hc.pla_att_q);
            }
        }
        if (has_pla_str && ps_mapped[0][0]) {
            pss1l_x = make2("pss1l_x", "PS1L (str) Q vs X;X [mm];Q_{L}",
                            hc.focal_x_2d_mm, hc.pla_str_q);
            pss1r_x = make2("pss1r_x", "PS1R (str) Q vs X;X [mm];Q_{R}",
                            hc.focal_x_2d_mm, hc.pla_str_q);
            pss1_x = make2("pss1_x", "PS1 (str) Q_{ave} vs X;X [mm];Q_{ave}",
                           hc.focal_x_2d_mm, hc.pla_str_q);
        }
    }

    PlasticSummary fill_event(const EventBatch& batch,
                              std::size_t ev,
                              const Track* best_track,
                              double best_thx_deg,
                              double best_thy_deg,
                              const std::array<Int_t, 4>& vdc_nhit) {
        PlasticSummary ps{};
        constexpr std::uint64_t kMaxInt32 =
            static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max());

        for (std::size_t g = 0; g < 2; ++g) {
            for (std::size_t k = 0; k < 3; ++k) {
                pla_hits[g][k][0].clear();
                pla_hits[g][k][1].clear();
                coinc_qave[g][k].clear();
            }
        }
        x1_wires.clear();
        x2_wires.clear();

        // 1. Single scan over calibrated signals (VDC raw, plastics, RF bounds)
        const auto sigs = batch.event_signals(ev);
        std::size_t rf_cnt = 0;
        std::size_t rf_begin = sigs.size();
        std::size_t rf_end = 0;
        for (std::size_t si = 0; si < sigs.size(); ++si) {
            const auto& sig = sigs[si];
            if (sig.category == signal_cat::kVdc) {
                if (sig.detector_id >= 0 && sig.detector_id < 800) {
                    wire_id->FillInt(sig.detector_id);
                    wire_time->FillIntX(sig.detector_id, sig.time_ns);
                    wire_tot->FillIntX(sig.detector_id, sig.tot_ns);
                }
            } else if (sig.category == signal_cat::kPlasticStraight) {
                if (sig.detector_id >= 0 && sig.detector_id < 6) {
                    const auto ps_idx = static_cast<std::size_t>(sig.detector_id / 2);
                    const auto side = static_cast<std::size_t>(sig.detector_id % 2);
                    pla_hits[0][ps_idx][side].push_back(PlaHitTQ{sig.time_ns, sig.tot_ns});
                }
            } else if (sig.category == signal_cat::kPlasticAttenuated) {
                if (sig.detector_id >= 0 && sig.detector_id < 6) {
                    const auto ps_idx = static_cast<std::size_t>(sig.detector_id / 2);
                    const auto side = static_cast<std::size_t>(sig.detector_id % 2);
                    pla_hits[1][ps_idx][side].push_back(PlaHitTQ{sig.time_ns, sig.tot_ns});
                }
            } else if (sig.category == signal_cat::kRf) {
                if (rf_cnt == 0) rf_begin = si;
                rf_end = si + 1;
                ++rf_cnt;
            }
        }

        // 2. VDC plane hits (0-based wires: drift time, multiplicity, wire correlation, mean ToT, efficiency)
        std::array<double, 4> plane_tot_sum{};
        const auto phs = batch.event_plane_hits(ev);
        for (const auto& ph : phs) {
            if (ph.plane >= 4) continue;
            const auto p = static_cast<std::size_t>(ph.plane);
            const int w0 = static_cast<int>(ph.wire);
            const int global_w = calib.plane_wire_starts[p] + w0;
            if (global_w >= 0 && global_w < 800) {
                wire_dt->FillIntX(global_w, ph.dt_ns);
            }
            if (std::isfinite(ph.tot_ns)) plane_tot_sum[p] += ph.tot_ns;
            if (p == 0 && w0 >= 0 && w0 < 192) x1_wires.push_back(w0);
            else if (p == 2 && w0 >= 0 && w0 < 192) x2_wires.push_back(w0);
        }

        for (std::size_t p = 0; p < 4; ++p) {
            mult_plane[p]->FillInt(vdc_nhit[p]);
        }
        for (int w1 : x1_wires) {
            for (int w2 : x2_wires) {
                id_x1_x2->FillInt2(w1, w2);
            }
        }
        if (vdc_nhit[0] > 0 && vdc_nhit[2] > 0) {
            qave_x1_x2->Fill(plane_tot_sum[0] / static_cast<double>(vdc_nhit[0]),
                             plane_tot_sum[2] / static_cast<double>(vdc_nhit[2]));
        }
        if (vdc_nhit[1] > 0 && vdc_nhit[3] > 0) {
            qave_u1_u2->Fill(plane_tot_sum[1] / static_cast<double>(vdc_nhit[1]),
                             plane_tot_sum[3] / static_cast<double>(vdc_nhit[3]));
        }

        if (has_eff && batch.reference_count[ev] == 1) {
            const auto passed = planes_with_three_wires(phs);
            for (std::size_t p = 0; p < 4; ++p) {
                eff_plane[p]->FillInt(passed[p] ? 1 : 0);
            }
        }

        // 3. Representative good_fit focal-plane track (at most 1 per event; angles in deg)
        if (best_track) {
            h_x->Fill(best_track->x_mm);
            h_y->Fill(best_track->y_mm);
            h_x_thx->Fill(best_track->x_mm, best_thx_deg);
            h_y_thy->Fill(best_track->y_mm, best_thy_deg);
            h_xf_thx->Fill(best_track->x_mm + y_proj_z_mm * best_track->a_slope, best_thx_deg);
            h_yf_thy->Fill(best_track->y_mm + y_proj_z_mm * best_track->b_slope, best_thy_deg);
            h_y_thx->Fill(best_thx_deg, best_track->y_mm);
            h_xy->Fill(best_track->x_mm, best_track->y_mm);
        }

        // 4. Plastics (straight & attenuated) + PlasticSummary + X / X1 correlations
        const bool has_x1 = !x1_wires.empty();
        const int x1_first = has_x1 ? x1_wires[0] : 0;
        const double coinc_ns = calib.pl_coincidence_ns;
        std::array<double, 3> str_tave{kNaN, kNaN, kNaN};

        for (std::size_t g = 0; g < 2; ++g) {
            const bool group_active = pla[g].active;
            for (std::size_t k = 0; k < 3; ++k) {
                auto& s = pla[g].ps[k];
                const bool fill_s = group_active && s.active;
                const auto& ls = pla_hits[g][k][0];
                const auto& rs = pla_hits[g][k][1];

                if (fill_s) {
                    for (const auto& l : ls) {
                        s.t_l->Fill(l.t);
                        s.q_l->Fill(l.q);
                        if (has_x1) s.x1_ql->FillIntX(x1_first, l.q);
                        if (best_track) {
                            if (g == 1 && ps_l_x[k]) ps_l_x[k]->Fill(best_track->x_mm, l.q);
                            else if (g == 0 && k == 0 && pss1l_x) pss1l_x->Fill(best_track->x_mm, l.q);
                        }
                    }
                    for (const auto& r : rs) {
                        s.t_r->Fill(r.t);
                        s.q_r->Fill(r.q);
                        if (has_x1) s.x1_qr->FillIntX(x1_first, r.q);
                        if (best_track) {
                            if (g == 1 && ps_r_x[k]) ps_r_x[k]->Fill(best_track->x_mm, r.q);
                            else if (g == 0 && k == 0 && pss1r_x) pss1r_x->Fill(best_track->x_mm, r.q);
                        }
                    }
                }

                if (ls.empty() || rs.empty()) continue;

                std::uint64_t pairs = 0;
                double first_lt = 0.0, first_rt = 0.0;
                double first_lq = 0.0, first_rq = 0.0;
                for (const auto& l : ls) {
                    for (const auto& r : rs) {
                        const double t_diff = l.t - r.t;
                        if (std::abs(t_diff) > coinc_ns) continue;
                        if (pairs == 0) {
                            first_lt = l.t;
                            first_rt = r.t;
                            first_lq = l.q;
                            first_rq = r.q;
                        }
                        if (pairs < kMaxInt32) ++pairs;
                        if (fill_s) {
                            const double t_ave = 0.5 * (l.t + r.t);
                            const double q_ave = (l.q > 0.0 && r.q > 0.0) ? std::sqrt(l.q * r.q) : 0.0;
                            const double q_diff = l.q - r.q;
                            s.t_ave->Fill(t_ave);
                            s.t_diff->Fill(t_diff);
                            s.t_lr->Fill(l.t, r.t);
                            s.q_ave->Fill(q_ave);
                            s.q_diff->Fill(q_diff);
                            s.q_lr->Fill(l.q, r.q);
                            coinc_qave[g][k].push_back(q_ave);
                            if (best_track) {
                                s.x_qave->Fill(best_track->x_mm, q_ave);
                                if (g == 1 && ps_x[k]) ps_x[k]->Fill(best_track->x_mm, q_ave);
                                else if (g == 0 && k == 0 && pss1_x) pss1_x->Fill(best_track->x_mm, q_ave);
                            }
                        }
                    }
                }
                if (g == 0) {
                    ps.npair[k] = static_cast<std::int32_t>(pairs);
                    if (pairs == 1) {
                        if (first_lq >= 0.0 && first_rq >= 0.0 &&
                            std::isfinite(first_lq) && std::isfinite(first_rq)) {
                            ps.tot_geo_ns[k] = std::sqrt(first_lq * first_rq);
                        }
                        ps.tdiff_ns[k] = first_lt - first_rt;
                        str_tave[k] = 0.5 * (first_lt + first_rt);
                    }
                } else {
                    ps.att_npair[k] = static_cast<std::int32_t>(pairs);
                    if (pairs == 1) {
                        if (first_lq >= 0.0 && first_rq >= 0.0 &&
                            std::isfinite(first_lq) && std::isfinite(first_rq)) {
                            ps.att_tot_geo_ns[k] = std::sqrt(first_lq * first_rq);
                        }
                    }
                }
            }
            if (group_active && pla[g].de2_de1) {
                for (double q1 : coinc_qave[g][0]) {
                    for (double q2 : coinc_qave[g][1]) {
                        pla[g].de2_de1->Fill(q1, q2);
                    }
                }
            }
        }

        // Compute RF summary identically to compute_plastic_summary()
        if (calib.rf_enabled) {
            ps.rf_nhit = static_cast<std::int32_t>(std::min<std::uint64_t>(rf_cnt, kMaxInt32));
            if (rf_cnt >= 1) {
                std::uint64_t ref_pairs = 0;
                double t_ref = kNaN;
                if ((calib.pl_ref_left_id == 0 && calib.pl_ref_right_id == 1) ||
                    (calib.pl_ref_left_id == 2 && calib.pl_ref_right_id == 3) ||
                    (calib.pl_ref_left_id == 4 && calib.pl_ref_right_id == 5)) {
                    const auto idx = static_cast<std::size_t>(calib.pl_ref_left_id / 2);
                    ref_pairs = static_cast<std::uint64_t>(ps.npair[idx]);
                    t_ref = str_tave[idx];
                } else {
                    for (const auto& l : sigs) {
                        if (l.category != signal_cat::kPlasticStraight ||
                            l.detector_id != calib.pl_ref_left_id) continue;
                        for (const auto& r : sigs) {
                            if (r.category != signal_cat::kPlasticStraight ||
                                r.detector_id != calib.pl_ref_right_id) continue;
                            if (std::abs(l.time_ns - r.time_ns) <= coinc_ns) {
                                if (ref_pairs == 0) t_ref = 0.5 * (l.time_ns + r.time_ns);
                                if (ref_pairs < kMaxInt32) ++ref_pairs;
                                if (ref_pairs >= 2) break;
                            }
                        }
                        if (ref_pairs >= 2) break;
                    }
                }
                if (ref_pairs == 1 && std::isfinite(t_ref)) {
                    bool found_rf = false;
                    double best_abs = 0.0;
                    double best_dt = 0.0;
                    for (std::size_t i = rf_begin; i < rf_end; ++i) {
                        if (sigs[i].category != signal_cat::kRf) continue;
                        const double dt = sigs[i].time_ns - t_ref;
                        if (!std::isfinite(dt)) continue;
                        const double adt = std::abs(dt);
                        if (!found_rf || adt < best_abs ||
                            (adt == best_abs && dt >= 0.0 && best_dt < 0.0)) {
                            found_rf = true;
                            best_abs = adt;
                            best_dt = dt;
                        }
                    }
                    if (found_rf) {
                        ps.rf_time_ns = best_dt;
                    }
                }
            }
        }

        // 5. Cross-detector correlations (U1 ToT vs PS1, RF vs PS dE)
        if (qu1_ps1 && vdc_nhit[1] > 0 && !coinc_qave[1][0].empty()) {
            const double qu1_ave = plane_tot_sum[1] / static_cast<double>(vdc_nhit[1]);
            for (double q1 : coinc_qave[1][0]) {
                qu1_ps1->Fill(qu1_ave, q1);
            }
        }

        // Fill hist/corr/rf_t ONLY when ps.rf_time_ns is finite (unique t_ref; never raw HBF time).
        if (has_rf && std::isfinite(ps.rf_time_ns)) {
            rf_t->Fill(ps.rf_time_ns);
            if (de_rf_group >= 0) {
                const auto dg = static_cast<std::size_t>(de_rf_group);
                if (de1_rf) {
                    for (double q1 : coinc_qave[dg][0]) de1_rf->Fill(ps.rf_time_ns, q1);
                }
                if (de2_rf) {
                    for (double q2 : coinc_qave[dg][1]) de2_rf->Fill(ps.rf_time_ns, q2);
                }
            }
        }
        return ps;
    }

    void write_to(TFile& file) const {
        TDirectory* d_hist = file.mkdir("hist", "GR Standard Histograms");
        if (!d_hist) throw std::runtime_error("failed creating ROOT directory 'hist'");

        // hist/vdc/
        TDirectory* d_vdc = d_hist->mkdir("vdc", "VDC & Focal-Plane Histograms");
        write_hist_to_dir(d_vdc, wire_id.get());
        write_hist_to_dir(d_vdc, wire_time.get());
        write_hist_to_dir(d_vdc, wire_tot.get());
        write_hist_to_dir(d_vdc, wire_dt.get());
        for (const auto& h : mult_plane) write_hist_to_dir(d_vdc, h.get());
        write_hist_to_dir(d_vdc, id_x1_x2.get());
        write_hist_to_dir(d_vdc, qave_x1_x2.get());
        write_hist_to_dir(d_vdc, qave_u1_u2.get());
        write_hist_to_dir(d_vdc, h_x.get());
        write_hist_to_dir(d_vdc, h_y.get());
        write_hist_to_dir(d_vdc, h_x_thx.get());
        write_hist_to_dir(d_vdc, h_y_thy.get());
        write_hist_to_dir(d_vdc, h_xf_thx.get());
        write_hist_to_dir(d_vdc, h_yf_thy.get());
        write_hist_to_dir(d_vdc, h_y_thx.get());
        write_hist_to_dir(d_vdc, h_xy.get());

        // hist/pla_str/ and hist/pla_att/
        static constexpr std::array<const char*, 2> kPlaDirs{"pla_str", "pla_att"};
        static constexpr std::array<const char*, 2> kPlaTitles{"Plastic Straight", "Plastic Attenuated"};
        for (std::size_t g = 0; g < 2; ++g) {
            if (!pla[g].active) continue;
            TDirectory* d_pg = d_hist->mkdir(kPlaDirs[g], kPlaTitles[g]);
            for (std::size_t k = 0; k < 3; ++k) {
                const auto& s = pla[g].ps[k];
                if (!s.active) continue;
                const std::string sub = "ps" + std::to_string(k + 1);
                TDirectory* d_ps = d_pg->mkdir(sub.c_str(), sub.c_str());
                write_hist_to_dir(d_ps, s.t_l.get());
                write_hist_to_dir(d_ps, s.t_r.get());
                write_hist_to_dir(d_ps, s.t_ave.get());
                write_hist_to_dir(d_ps, s.t_diff.get());
                write_hist_to_dir(d_ps, s.t_lr.get());
                write_hist_to_dir(d_ps, s.q_l.get());
                write_hist_to_dir(d_ps, s.q_r.get());
                write_hist_to_dir(d_ps, s.q_ave.get());
                write_hist_to_dir(d_ps, s.q_diff.get());
                write_hist_to_dir(d_ps, s.q_lr.get());
                write_hist_to_dir(d_ps, s.x1_ql.get());
                write_hist_to_dir(d_ps, s.x1_qr.get());
                write_hist_to_dir(d_ps, s.x_qave.get());
            }
            write_hist_to_dir(d_pg, pla[g].de2_de1.get());
        }

        // hist/eff/
        if (has_eff) {
            TDirectory* d_eff = d_hist->mkdir("eff", "VDC Plane Efficiency");
            for (const auto& h : eff_plane) write_hist_to_dir(d_eff, h.get());
        }

        // hist/corr/
        const bool any_corr = rf_t || de1_rf || de2_rf || qu1_ps1 || pss1l_x || pss1r_x || pss1_x ||
                              ps_l_x[0] || ps_l_x[1] || ps_l_x[2];
        if (any_corr) {
            TDirectory* d_corr = d_hist->mkdir("corr", "Cross-Detector Correlations");
            write_hist_to_dir(d_corr, rf_t.get());
            write_hist_to_dir(d_corr, de1_rf.get());
            write_hist_to_dir(d_corr, de2_rf.get());
            write_hist_to_dir(d_corr, qu1_ps1.get());
            for (std::size_t k = 0; k < 3; ++k) {
                write_hist_to_dir(d_corr, ps_l_x[k].get());
                write_hist_to_dir(d_corr, ps_r_x[k].get());
                write_hist_to_dir(d_corr, ps_x[k].get());
            }
            write_hist_to_dir(d_corr, pss1l_x.get());
            write_hist_to_dir(d_corr, pss1r_x.get());
            write_hist_to_dir(d_corr, pss1_x.get());
        }
    }
};

} // namespace

struct RootOutputWriter::Impl {
    fs::path output_path;
    const DetectorCalib& calib;
    RootWriteOptions opts;
    bool has_kinematics{false};
    bool finalized{false};

    AtomicOutputFile staging;
    std::unique_ptr<TFile> file;
    std::unique_ptr<TTree> tree;
    std::unique_ptr<GrHistSuite> hist_suite;

    // Summary (fixed-size scalar & fixed-array branches ONLY)
    UInt_t ev_u32{0};
    UInt_t run_u32{0};
    UInt_t hbf_id{kAbsentU32};
    UInt_t trg_time{kAbsentU32};
    UChar_t trg_win{0};
    Bool_t win_complete{false};
    UInt_t status_flags{0};
    UInt_t ref_cnt{0};

    Bool_t good_fit{false};
    Int_t ntrack{0};
    Double_t grx{kNaN}, gry{kNaN}, grthx{kNaN}, grthy{kNaN}, grssr{kNaN};
    Double_t grp_rela{kNaN}, grp{kNaN}, gre{kNaN};

    std::array<Int_t, 4> vdc_nhit{};
    std::array<Int_t, 4> vdc_nclst{};
    std::array<Double_t, 4> vdc_pos{{kNaN, kNaN, kNaN, kNaN}};

    std::array<Int_t, 3> pla_npair{};
    std::array<Double_t, 3> pla_tot_geo{{kNaN, kNaN, kNaN}};
    std::array<Double_t, 3> pla_tdiff{{kNaN, kNaN, kNaN}};
    std::array<Int_t, 3> pla_att_npair{};
    std::array<Double_t, 3> pla_att_tot_geo{{kNaN, kNaN, kNaN}};
    Int_t rf_nhit{0};
    Double_t rf_time{kNaN};

    // Tracks detail (variable-length arrays indexed by ntrack)
    std::vector<Double_t> tr_x{std::vector<Double_t>(16)};
    std::vector<Double_t> tr_y{std::vector<Double_t>(16)};
    std::vector<Double_t> tr_thx{std::vector<Double_t>(16)};
    std::vector<Double_t> tr_thy{std::vector<Double_t>(16)};
    std::vector<Double_t> tr_ssr{std::vector<Double_t>(16)};
    std::vector<Int_t> tr_id{std::vector<Int_t>(16)};
    std::vector<Double_t> tr_ref{std::vector<Double_t>(16)};
    std::vector<Double_t> tr_p_rela{std::vector<Double_t>(16)};
    std::vector<Double_t> tr_p{std::vector<Double_t>(16)};
    std::vector<Double_t> tr_e{std::vector<Double_t>(16)};
    TBranch *b_tx{nullptr}, *b_ty{nullptr}, *b_tthx{nullptr}, *b_tthy{nullptr},
        *b_tssr{nullptr}, *b_tid{nullptr}, *b_tref{nullptr},
        *b_tprela{nullptr}, *b_tp{nullptr}, *b_te{nullptr};

    // Full detail (boards, VDC hits, clusters, members, raw hits, signals)
    Int_t nboard{0}, nhit{0}, ncluster{0}, nmember{0}, nraw{0}, nsignal{0};

    std::vector<Int_t> tr_cl{std::vector<Int_t>(16 * 4)};
    TBranch* b_tcl{nullptr};

    std::vector<UInt_t> board_fid{std::vector<UInt_t>(32)};
    std::vector<UShort_t> board_hbfl{std::vector<UShort_t>(32)};
    TBranch *b_bfid{nullptr}, *b_bhbfl{nullptr};

    std::vector<UChar_t> hit_p{std::vector<UChar_t>(256)};
    std::vector<Short_t> hit_w{std::vector<Short_t>(256)};
    std::vector<Double_t> hit_dt{std::vector<Double_t>(256)}, hit_tot{std::vector<Double_t>(256)},
        hit_dl{std::vector<Double_t>(256)}, hit_ref{std::vector<Double_t>(256)};
    TBranch *b_hp{nullptr}, *b_hw{nullptr}, *b_hdt{nullptr}, *b_htot{nullptr},
        *b_hdl{nullptr}, *b_href{nullptr};

    std::vector<UChar_t> cl_p{std::vector<UChar_t>(64)};
    std::vector<Double_t> cl_pos{std::vector<Double_t>(64)}, cl_ang{std::vector<Double_t>(64)},
        cl_ref{std::vector<Double_t>(64)};
    TBranch *b_cp{nullptr}, *b_cpos{nullptr}, *b_cang{nullptr}, *b_cref{nullptr};

    std::vector<Int_t> mem_cl{std::vector<Int_t>(256)};
    std::vector<Int_t> mem_hi{std::vector<Int_t>(64)};
    std::vector<Short_t> mem_w{std::vector<Short_t>(256)};
    std::vector<Double_t> mem_dt{std::vector<Double_t>(256)}, mem_sdl{std::vector<Double_t>(256)};
    TBranch *b_mc{nullptr}, *b_mhi{nullptr}, *b_mw{nullptr}, *b_mdt{nullptr}, *b_msd{nullptr};

    std::vector<UInt_t> raw_fid{std::vector<UInt_t>(256)}, raw_tdc{std::vector<UInt_t>(256)},
        raw_tot{std::vector<UInt_t>(256)};
    std::vector<UShort_t> raw_ftype{std::vector<UShort_t>(256)}, raw_ch{std::vector<UShort_t>(256)};
    std::vector<UChar_t> raw_tag{std::vector<UChar_t>(256)}, raw_htot{std::vector<UChar_t>(256)};
    TBranch *b_rfid{nullptr}, *b_rft{nullptr}, *b_rch{nullptr}, *b_rtag{nullptr},
        *b_rht{nullptr}, *b_rtdc{nullptr}, *b_rtot{nullptr};

    std::vector<UShort_t> sig_cat{std::vector<UShort_t>(256)};
    std::vector<Short_t> sig_id{std::vector<Short_t>(256)};
    std::vector<Double_t> sig_t{std::vector<Double_t>(256)}, sig_q{std::vector<Double_t>(256)};
    TBranch *b_sc{nullptr}, *b_si{nullptr}, *b_st{nullptr}, *b_sq{nullptr};

    Impl(const fs::path& p, const DetectorCalib& c, RootWriteOptions o)
        : output_path(p),
          calib(c),
          opts(std::move(o)),
          has_kinematics(c.kinematics.central_momentum_mev_c > 0.0),
          staging(p, opts.allow_overwrite, opts.source_input_path) {
        staging.close_descriptor_keep_temp();
        const int compression =
            ROOT::CompressionSettings(ROOT::RCompressionSetting::EAlgorithm::kZSTD, 1);
        file = std::make_unique<TFile>(staging.temp_path().string().c_str(), "RECREATE", "", compression);
        if (!file || file->IsZombie() || file->TestBit(TFile::kWriteError)) {
            if (file) file->Close();
            staging.abort();
            throw std::runtime_error("cannot create ROOT staging file for: " + output_path.string());
        }
        TTree::SetMaxTreeSize(std::numeric_limits<Long64_t>::max());

        init_tree();
        if (opts.pipeline_opts.hist.enabled) {
            hist_suite = std::make_unique<GrHistSuite>(calib, opts.pipeline_opts);
        }
    }

    void init_tree() {
        file->cd();
        tree = std::make_unique<TTree>("tree", "GR reconstruction");

        constexpr Int_t kSummaryBasket = 128000;
        constexpr Int_t kFullBasket = 64000;

        // Summary: 100% fixed-size scalar / fixed-array branches ONLY
        tree->Branch("event", &ev_u32, "event/i", kSummaryBasket);
        tree->Branch("run", &run_u32, "run/i", kSummaryBasket);
        tree->Branch("hbf_id", &hbf_id, "hbf_id/i", kSummaryBasket);
        tree->Branch("trigger_time_4ns", &trg_time, "trigger_time_4ns/i", kSummaryBasket);
        tree->Branch("trigger_window_flags", &trg_win, "trigger_window_flags/b", kSummaryBasket);
        tree->Branch("window_complete", &win_complete, "window_complete/O", kSummaryBasket);
        tree->Branch("status_flags", &status_flags, "status_flags/i", kSummaryBasket);
        tree->Branch("reference_count", &ref_cnt, "reference_count/i", kSummaryBasket);

        tree->Branch("good_fit", &good_fit, "good_fit/O", kSummaryBasket);
        tree->Branch("ntrack", &ntrack, "ntrack/I", kSummaryBasket);
        tree->Branch("grx", &grx, "grx/D", kSummaryBasket);
        tree->Branch("gry", &gry, "gry/D", kSummaryBasket);
        tree->Branch("grthx", &grthx, "grthx/D", kSummaryBasket);
        tree->Branch("grthy", &grthy, "grthy/D", kSummaryBasket);
        tree->Branch("grssr", &grssr, "grssr/D", kSummaryBasket);
        tree->Branch("grp_rela", &grp_rela, "grp_rela/D", kSummaryBasket);
        tree->Branch("grp", &grp, "grp/D", kSummaryBasket);
        tree->Branch("gre", &gre, "gre/D", kSummaryBasket);

        tree->Branch("vdc_nhit", vdc_nhit.data(), "vdc_nhit[4]/I", kSummaryBasket);
        tree->Branch("vdc_nclst", vdc_nclst.data(), "vdc_nclst[4]/I", kSummaryBasket);
        tree->Branch("vdc_pos", vdc_pos.data(), "vdc_pos[4]/D", kSummaryBasket);

        tree->Branch("pla_npair", pla_npair.data(), "pla_npair[3]/I", kSummaryBasket);
        tree->Branch("pla_tot_geo", pla_tot_geo.data(), "pla_tot_geo[3]/D", kSummaryBasket);
        tree->Branch("pla_tdiff", pla_tdiff.data(), "pla_tdiff[3]/D", kSummaryBasket);
        tree->Branch("pla_att_npair", pla_att_npair.data(), "pla_att_npair[3]/I", kSummaryBasket);
        tree->Branch("pla_att_tot_geo", pla_att_tot_geo.data(), "pla_att_tot_geo[3]/D", kSummaryBasket);
        tree->Branch("rf_nhit", &rf_nhit, "rf_nhit/I", kSummaryBasket);
        tree->Branch("rf_time", &rf_time, "rf_time/D", kSummaryBasket);

        const bool want_tracks =
            (opts.detail == SaveDetail::Tracks || opts.detail == SaveDetail::Full);
        const bool want_full = (opts.detail == SaveDetail::Full);

        if (want_tracks) {
            b_tx = tree->Branch("track_x", tr_x.data(), "track_x[ntrack]/D", kSummaryBasket);
            b_ty = tree->Branch("track_y", tr_y.data(), "track_y[ntrack]/D", kSummaryBasket);
            b_tthx = tree->Branch("track_thx", tr_thx.data(), "track_thx[ntrack]/D", kSummaryBasket);
            b_tthy = tree->Branch("track_thy", tr_thy.data(), "track_thy[ntrack]/D", kSummaryBasket);
            b_tssr = tree->Branch("track_ssr", tr_ssr.data(), "track_ssr[ntrack]/D", kSummaryBasket);
            b_tid = tree->Branch("track_id", tr_id.data(), "track_id[ntrack]/I", kSummaryBasket);
            b_tref = tree->Branch("track_ref", tr_ref.data(), "track_ref[ntrack]/D", kSummaryBasket);
            b_tprela = tree->Branch("track_p_rela", tr_p_rela.data(), "track_p_rela[ntrack]/D", kSummaryBasket);
            b_tp = tree->Branch("track_p", tr_p.data(), "track_p[ntrack]/D", kSummaryBasket);
            b_te = tree->Branch("track_e", tr_e.data(), "track_e[ntrack]/D", kSummaryBasket);
        }

        if (want_full) {
            b_tcl = tree->Branch("track_cluster_index", tr_cl.data(), "track_cluster_index[ntrack][4]/I", kFullBasket);

            tree->Branch("nboard", &nboard, "nboard/I", kFullBasket);
            b_bfid = tree->Branch("board_fem_id", board_fid.data(), "board_fem_id[nboard]/i", kFullBasket);
            b_bhbfl = tree->Branch("board_hb_flags", board_hbfl.data(), "board_hb_flags[nboard]/s", kFullBasket);

            tree->Branch("nhit", &nhit, "nhit/I", kFullBasket);
            b_hp = tree->Branch("hit_plane", hit_p.data(), "hit_plane[nhit]/b", kFullBasket);
            b_hw = tree->Branch("hit_wire", hit_w.data(), "hit_wire[nhit]/S", kFullBasket);
            b_hdt = tree->Branch("hit_dt", hit_dt.data(), "hit_dt[nhit]/D", kFullBasket);
            b_htot = tree->Branch("hit_tot", hit_tot.data(), "hit_tot[nhit]/D", kFullBasket);
            b_hdl = tree->Branch("hit_drift_mm", hit_dl.data(), "hit_drift_mm[nhit]/D", kFullBasket);
            b_href = tree->Branch("hit_ref", hit_ref.data(), "hit_ref[nhit]/D", kFullBasket);

            tree->Branch("ncluster", &ncluster, "ncluster/I", kFullBasket);
            b_cp = tree->Branch("cluster_plane", cl_p.data(), "cluster_plane[ncluster]/b", kFullBasket);
            b_cpos = tree->Branch("cluster_pos", cl_pos.data(), "cluster_pos[ncluster]/D", kFullBasket);
            b_cang = tree->Branch("cluster_slope_ratio", cl_ang.data(), "cluster_slope_ratio[ncluster]/D", kFullBasket);
            b_cref = tree->Branch("cluster_ref", cl_ref.data(), "cluster_ref[ncluster]/D", kFullBasket);

            tree->Branch("nmember", &nmember, "nmember/I", kFullBasket);
            b_mc = tree->Branch("member_cluster", mem_cl.data(), "member_cluster[nmember]/I", kFullBasket);
            b_mhi = tree->Branch("member_hit_index", mem_hi.data(), "member_hit_index[nmember]/I", kFullBasket);
            b_mw = tree->Branch("member_wire", mem_w.data(), "member_wire[nmember]/S", kFullBasket);
            b_mdt = tree->Branch("member_dt", mem_dt.data(), "member_dt[nmember]/D", kFullBasket);
            b_msd = tree->Branch("member_signed_drift_mm", mem_sdl.data(), "member_signed_drift_mm[nmember]/D", kFullBasket);

            tree->Branch("nraw", &nraw, "nraw/I", kFullBasket);
            b_rfid = tree->Branch("raw_fem_id", raw_fid.data(), "raw_fem_id[nraw]/i", kFullBasket);
            b_rft = tree->Branch("raw_fem_type", raw_ftype.data(), "raw_fem_type[nraw]/s", kFullBasket);
            b_rch = tree->Branch("raw_channel", raw_ch.data(), "raw_channel[nraw]/s", kFullBasket);
            b_rtag = tree->Branch("raw_tag", raw_tag.data(), "raw_tag[nraw]/b", kFullBasket);
            b_rht = tree->Branch("raw_has_tot", raw_htot.data(), "raw_has_tot[nraw]/b", kFullBasket);
            b_rtdc = tree->Branch("raw_tdc", raw_tdc.data(), "raw_tdc[nraw]/i", kFullBasket);
            b_rtot = tree->Branch("raw_tot", raw_tot.data(), "raw_tot[nraw]/i", kFullBasket);

            tree->Branch("nsignal", &nsignal, "nsignal/I", kFullBasket);
            b_sc = tree->Branch("signal_category", sig_cat.data(), "signal_category[nsignal]/s", kFullBasket);
            b_si = tree->Branch("signal_id", sig_id.data(), "signal_id[nsignal]/S", kFullBasket);
            b_st = tree->Branch("signal_time", sig_t.data(), "signal_time[nsignal]/D", kFullBasket);
            b_sq = tree->Branch("signal_tot", sig_q.data(), "signal_tot[nsignal]/D", kFullBasket);
        }
    }

    void fill_batch(const EventBatch& batch) {
        const bool want_tracks =
            (opts.detail == SaveDetail::Tracks || opts.detail == SaveDetail::Full);
        const bool want_full = (opts.detail == SaveDetail::Full);

        for (std::size_t ev = 0; ev < batch.num_events(); ++ev) {
            ev_u32 = static_cast<UInt_t>(batch.event_index[ev]);
            run_u32 = static_cast<UInt_t>(batch.run[ev]);
            hbf_id = batch.has_heartbeat[ev] ? batch.hbf_id[ev] : kAbsentU32;
            trg_time = batch.has_trigger[ev] ? batch.trigger_time_4ns[ev] : kAbsentU32;
            trg_win = batch.trigger_window_flags[ev];
            win_complete =
                ((batch.tf_type[ev] & 0xe000u) == 0 && batch.trigger_window_flags[ev] == 0);
            status_flags = batch.status_flags[ev];
            ref_cnt = batch.reference_count[ev];

            const auto trks = batch.event_tracks(ev);
            const Track* best = select_best_track(trks);
            good_fit = (best != nullptr);
            ntrack = static_cast<Int_t>(trks.size());

            if (best) {
                grx = best->x_mm;
                gry = best->y_mm;
                grthx = best->thx_deg();
                grthy = best->thy_deg();
                grssr = best->ssr;
                grp_rela = best->delta_percent;
                grp = has_kinematics ? best->momentum_mev_c : kNaN;
                gre = has_kinematics ? best->kinetic_energy_mev : kNaN;
                vdc_pos = best->cluster_pos_wire;
            } else {
                grx = gry = grthx = grthy = grssr = kNaN;
                grp_rela = grp = gre = kNaN;
                vdc_pos.fill(kNaN);
            }

            const auto phs = batch.event_plane_hits(ev);
            vdc_nhit.fill(0);
            for (const auto& ph : phs) {
                if (ph.plane < 4) vdc_nhit[ph.plane] += 1;
            }

            const auto cls = batch.event_clusters(ev);
            vdc_nclst.fill(0);
            for (const auto& c : cls) {
                if (c.plane < 4) vdc_nclst[c.plane] += 1;
            }

            const auto sigs = batch.event_signals(ev);
            const PlasticSummary ps = hist_suite
                                          ? hist_suite->fill_event(batch, ev, best, grthx, grthy, vdc_nhit)
                                          : compute_plastic_summary(sigs, calib);
            for (std::size_t i = 0; i < 3; ++i) {
                pla_npair[i] = ps.npair[i];
                pla_tot_geo[i] = ps.tot_geo_ns[i];
                pla_tdiff[i] = ps.tdiff_ns[i];
                pla_att_npair[i] = ps.att_npair[i];
                pla_att_tot_geo[i] = ps.att_tot_geo_ns[i];
            }
            rf_nhit = ps.rf_nhit;
            rf_time = ps.rf_time_ns;

            if (want_tracks) {
                ensure_branch_buffer(tr_x, trks.size(), b_tx);
                ensure_branch_buffer(tr_y, trks.size(), b_ty);
                ensure_branch_buffer(tr_thx, trks.size(), b_tthx);
                ensure_branch_buffer(tr_thy, trks.size(), b_tthy);
                ensure_branch_buffer(tr_ssr, trks.size(), b_tssr);
                ensure_branch_buffer(tr_id, trks.size(), b_tid);
                ensure_branch_buffer(tr_ref, trks.size(), b_tref);
                ensure_branch_buffer(tr_p_rela, trks.size(), b_tprela);
                ensure_branch_buffer(tr_p, trks.size(), b_tp);
                ensure_branch_buffer(tr_e, trks.size(), b_te);
                for (std::size_t i = 0; i < trks.size(); ++i) {
                    const bool is_best = (&trks[i] == best);
                    tr_x[i] = trks[i].x_mm;
                    tr_y[i] = trks[i].y_mm;
                    tr_thx[i] = is_best ? grthx : trks[i].thx_deg();
                    tr_thy[i] = is_best ? grthy : trks[i].thy_deg();
                    tr_ssr[i] = trks[i].ssr;
                    tr_id[i] = trks[i].track_id;
                    tr_ref[i] = trks[i].reference_ns;
                    tr_p_rela[i] = trks[i].delta_percent;
                    tr_p[i] = has_kinematics ? trks[i].momentum_mev_c : kNaN;
                    tr_e[i] = has_kinematics ? trks[i].kinetic_energy_mev : kNaN;
                }
            }

            if (want_full) {
                ensure_branch_buffer(tr_cl, 4 * trks.size(), b_tcl);
                for (std::size_t i = 0; i < trks.size(); ++i) {
                    for (std::size_t j = 0; j < 4; ++j) {
                        tr_cl[4 * i + j] = trks[i].cluster_indices[j];
                    }
                }

                const auto brds = batch.event_boards(ev);
                nboard = static_cast<Int_t>(brds.size());
                ensure_branch_buffer(board_fid, brds.size(), b_bfid);
                ensure_branch_buffer(board_hbfl, brds.size(), b_bhbfl);
                for (std::size_t i = 0; i < brds.size(); ++i) {
                    board_fid[i] = brds[i].fem_id;
                    board_hbfl[i] = brds[i].hb_flags;
                }

                nhit = static_cast<Int_t>(phs.size());
                ensure_branch_buffer(hit_p, phs.size(), b_hp);
                ensure_branch_buffer(hit_w, phs.size(), b_hw);
                ensure_branch_buffer(hit_dt, phs.size(), b_hdt);
                ensure_branch_buffer(hit_tot, phs.size(), b_htot);
                ensure_branch_buffer(hit_dl, phs.size(), b_hdl);
                ensure_branch_buffer(hit_ref, phs.size(), b_href);
                for (std::size_t i = 0; i < phs.size(); ++i) {
                    hit_p[i] = phs[i].plane;
                    hit_w[i] = phs[i].wire;
                    hit_dt[i] = phs[i].dt_ns;
                    hit_tot[i] = phs[i].tot_ns;
                    hit_dl[i] = phs[i].drift_mm;
                    hit_ref[i] = phs[i].reference_ns;
                }

                ncluster = static_cast<Int_t>(cls.size());
                ensure_branch_buffer(cl_p, cls.size(), b_cp);
                ensure_branch_buffer(cl_pos, cls.size(), b_cpos);
                ensure_branch_buffer(cl_ang, cls.size(), b_cang);
                ensure_branch_buffer(cl_ref, cls.size(), b_cref);
                for (std::size_t i = 0; i < cls.size(); ++i) {
                    cl_p[i] = cls[i].plane;
                    cl_pos[i] = cls[i].pos_wire;
                    cl_ang[i] = cls[i].angle;
                    cl_ref[i] = cls[i].reference_ns;
                }

                const auto mems = batch.event_members(ev);
                nmember = static_cast<Int_t>(mems.size());
                ensure_branch_buffer(mem_cl, mems.size(), b_mc);
                ensure_branch_buffer(mem_hi, mems.size(), b_mhi);
                ensure_branch_buffer(mem_w, mems.size(), b_mw);
                ensure_branch_buffer(mem_dt, mems.size(), b_mdt);
                ensure_branch_buffer(mem_sdl, mems.size(), b_msd);
                for (std::size_t i = 0; i < mems.size(); ++i) {
                    mem_cl[i] = mems[i].cluster_index;
                    mem_hi[i] = static_cast<Int_t>(mems[i].hit_index);
                    mem_w[i] = mems[i].wire;
                    mem_dt[i] = mems[i].dt_ns;
                    mem_sdl[i] = mems[i].signed_drift_mm;
                }

                const auto rhs = batch.event_raw_hits(ev);
                nraw = static_cast<Int_t>(rhs.size());
                ensure_branch_buffer(raw_fid, rhs.size(), b_rfid);
                ensure_branch_buffer(raw_ftype, rhs.size(), b_rft);
                ensure_branch_buffer(raw_ch, rhs.size(), b_rch);
                ensure_branch_buffer(raw_tag, rhs.size(), b_rtag);
                ensure_branch_buffer(raw_htot, rhs.size(), b_rht);
                ensure_branch_buffer(raw_tdc, rhs.size(), b_rtdc);
                ensure_branch_buffer(raw_tot, rhs.size(), b_rtot);
                for (std::size_t i = 0; i < rhs.size(); ++i) {
                    raw_fid[i] = rhs[i].fem_id;
                    raw_ftype[i] = rhs[i].fem_type;
                    raw_ch[i] = rhs[i].channel;
                    raw_tag[i] = rhs[i].word_tag;
                    raw_htot[i] = rhs[i].has_tot ? 1u : 0u;
                    raw_tdc[i] = rhs[i].raw_tdc;
                    raw_tot[i] = rhs[i].raw_tot;
                }

                nsignal = static_cast<Int_t>(sigs.size());
                ensure_branch_buffer(sig_cat, sigs.size(), b_sc);
                ensure_branch_buffer(sig_id, sigs.size(), b_si);
                ensure_branch_buffer(sig_t, sigs.size(), b_st);
                ensure_branch_buffer(sig_q, sigs.size(), b_sq);
                for (std::size_t i = 0; i < sigs.size(); ++i) {
                    sig_cat[i] = sigs[i].category;
                    sig_id[i] = sigs[i].detector_id;
                    sig_t[i] = sigs[i].time_ns;
                    sig_q[i] = sigs[i].tot_ns;
                }
            }

            if (tree->Fill() < 0) throw std::runtime_error("TTree::Fill failed on unified .root tree");
        }
    }
};

RootOutputWriter::RootOutputWriter(const fs::path& output_root_path,
                                   const DetectorCalib& calib,
                                   RootWriteOptions opts)
    : impl_(new Impl(output_root_path, calib, std::move(opts))) {}

RootOutputWriter::~RootOutputWriter() {
    if (impl_) {
        if (!impl_->finalized) {
            if (impl_->tree) impl_->tree->SetDirectory(nullptr);
            if (impl_->file) impl_->file->Close();
            impl_->staging.abort();
        }
        delete impl_;
    }
}

void RootOutputWriter::write_batch(const EventBatch& micro_batch) {
    impl_->fill_batch(micro_batch);
}

void RootOutputWriter::finalize(const RunProvenance& provenance,
                                const TriggerAssociationSummary& /*trigger_summary*/,
                                const FocalSpectrum1D& focal_x_spectrum,
                                const ContainerMetadata& input_container) {
    if (impl_->finalized) return;

    impl_->file->cd();
    if (impl_->tree) {
        if (impl_->tree->Write() <= 0) {
            throw std::runtime_error("TTree::Write failed on unified .root tree");
        }
        impl_->tree->SetDirectory(nullptr);
    }

    // TBrowser-ready TH1D focal-plane X histogram (populated from good_fit representative tracks)
    const HistAxis& fx_ax = focal_x_spectrum.axis;
    const int nbins = static_cast<int>(std::max<std::size_t>(1, fx_ax.nbins));
    std::ostringstream fx_title;
    fx_title << std::defaultfloat << "GR Focal-Plane X;X [mm];Counts / " << fx_ax.bin_width() << " mm";
    TH1D h_fx("focal_x", fx_title.str().c_str(), nbins, fx_ax.min, fx_ax.max);
    h_fx.SetDirectory(nullptr);
    double total = 0.0;
    const std::size_t expected_sz = static_cast<std::size_t>(nbins) + 2;
    for (int b = 0; b <= nbins + 1; ++b) {
        const double c = (focal_x_spectrum.bins.size() == expected_sz)
                             ? static_cast<double>(focal_x_spectrum.bins[static_cast<std::size_t>(b)])
                             : 0.0;
        h_fx.SetBinContent(b, c);
        total += c;
    }
    h_fx.SetEntries(total);
    if (h_fx.Write() <= 0) {
        throw std::runtime_error("TH1D::Write failed on focal_x");
    }

    if (impl_->hist_suite) {
        impl_->hist_suite->write_to(*impl_->file);
        impl_->file->cd();
    }

    const bool eff_complete = input_container.index_complete && !input_container.salvaged;
    const bool eff_salvaged = input_container.salvaged || !input_container.index_complete;
    const std::uint64_t eff_recovered =
        (input_container.recovered_events > 0 || !input_container.index_complete ||
         input_container.declared_events_known)
            ? input_container.recovered_events
            : provenance.stats.input_events;

    const auto& popts = impl_->opts.pipeline_opts;
    const auto& c = impl_->calib;
    const auto& kcfg = c.kinematics;

    std::ostringstream meta;
    meta << std::setprecision(17)
         << "{\"format\":\"root\""
         << ",\"schema_version\":\"" << escape_root_json(provenance.schema_version) << "\""
         << ",\"software_version\":\"" << escape_root_json(provenance.software_version) << "\""
         << ",\"run\":" << provenance.run
         << ",\"start_unixtime\":" << provenance.start_unixtime
         << ",\"calib_id\":\"" << escape_root_json(provenance.calib_id) << "\""
         << ",\"save_detail\":\"" << save_detail_name(impl_->opts.detail) << "\""
         << ",\"input_integrity\":{\"complete\":" << (eff_complete ? "true" : "false")
         << ",\"salvaged\":" << (eff_salvaged ? "true" : "false")
         << ",\"status\":\"" << grd_integrity_status_name(input_container.integrity) << "\""
         << ",\"reason\":\"" << escape_root_json(input_container.salvage_reason) << "\""
         << ",\"declared_events\":";
    if (input_container.declared_events_known) {
        meta << input_container.declared_events;
    } else if (eff_complete) {
        meta << eff_recovered;
    } else {
        meta << "null";
    }
    meta << ",\"recovered_events\":" << eff_recovered
         << ",\"verified_chunks\":" << input_container.verified_chunks
         << ",\"first_unreadable_offset\":";
    if (input_container.truncation_warning_offset.has_value()) {
        meta << *input_container.truncation_warning_offset;
    } else {
        meta << "null";
    }
    meta << "},\"gates\":{\"thx_min_deg\":" << popts.thx_min_deg
         << ",\"thx_max_deg\":" << popts.thx_max_deg
         << ",\"y_proj_z_mm\":" << popts.y_proj_z_mm
         << ",\"y_min_mm\":" << popts.y_min_mm
         << ",\"y_max_mm\":" << popts.y_max_mm
         << ",\"kev_per_mm\":" << popts.kev_per_mm
         << "},\"focal_x_axis\":{\"min\":" << fx_ax.min
         << ",\"max\":" << fx_ax.max
         << ",\"nbins\":" << fx_ax.nbins
         << "},\"hist_enabled\":" << (popts.hist.enabled ? "true" : "false")
         << ",\"kinematics\":{\"central_momentum_mev_c\":" << kcfg.central_momentum_mev_c
         << ",\"particle_mass_mev\":" << kcfg.particle_mass_mev
         << ",\"focal_dispersion_mm_per_pct\":" << kcfg.focal_dispersion_mm_per_pct << "}"
         << std::boolalpha
         << ",\"acquisition\":" << input_container.acquisition.json()
         << ",\"slicing_mismatch\":" << input_container.acquisition.differs_from(c)
         << ",\"calibration\":{\"sha256\":{";
    bool comma = false;
    for (const auto& file_entry : c.file_sha256) {
        if (comma) meta << ',';
        meta << '"' << escape_root_json(file_entry.first) << "\":\""
             << escape_root_json(file_entry.second) << '"';
        comma = true;
    }
    meta << "},\"runs\":\"" << c.applicable_runs_string() << "\""
         << ",\"run_mismatch\":" << provenance.run_mismatch_overridden
         << ",\"rf\":" << c.rf_enabled
         << ",\"hbf_order\":" << c.hbf_order
         << ",\"configured_window_4ns\":[-" << c.slicer_before_ticks << ',' << c.slicer_after_ticks << ']'
         << ",\"configured_trigger\":";
    if (c.full_hw_trigger) {
        meta << '[' << c.full_hw_trigger->fem_id << ',' << c.full_hw_trigger->channel << ']';
    } else {
        meta << "null";
    }
    meta << ",\"pl_ref_ids\":[" << c.pl_ref_left_id << ',' << c.pl_ref_right_id << ']'
         << ",\"pl_coincidence_ns\":" << c.pl_coincidence_ns
         << ",\"vdc_dt_ns\":[" << c.vdc_dt_min_ns << ',' << c.vdc_dt_max_ns << ',' << c.vdc_dt_nbins << ']'
         << ",\"fems\":[";
    comma = false;
    for (const auto& fem : c.expected_fems) {
        if (comma) meta << ',';
        meta << '[' << fem.fem_id << ',' << fem.fem_type << ']';
        comma = true;
    }
    meta << "]},\"reconstruction\":{\"cluster_time_window_ns\":" << popts.cluster_time_window_ns
         << ",\"cluster_min_hits\":" << popts.cluster_min_hits
         << ",\"cluster_max_hits\":" << popts.cluster_max_hits
         << ",\"cluster_min_wires\":" << popts.cluster_min_wires
         << ",\"cluster_pitch_factor\":" << popts.cluster_pitch_factor
         << ",\"track_seed_window_ns\":" << popts.track_seed_window_ns
         << ",\"track_max_ssr\":" << popts.track_max_ssr
         << ",\"require_complete_window\":" << popts.require_complete_window_for_tracks
         << "}}";

    if (TObjString(meta.str().c_str()).Write("gr_meta") <= 0) {
        throw std::runtime_error("failed writing gr_meta");
    }

    if (impl_->file->IsZombie() || impl_->file->TestBit(TFile::kWriteError)) {
        throw std::runtime_error("ROOT reported write error before close");
    }
    impl_->file->Close();
    if (impl_->file->TestBit(TFile::kWriteError)) {
        throw std::runtime_error("ROOT reported write error on close");
    }
    impl_->staging.commit();
    impl_->finalized = true;
}

void write_root_output(const EventBatch& batch,
                       const DetectorCalib& calib,
                       const TriggerAssociationSummary& trigger_summary,
                       const fs::path& output_root_path,
                       RootWriteOptions opts) {
    RootOutputWriter writer(output_root_path, calib, std::move(opts));
    writer.write_batch(batch);
    writer.finalize(batch.provenance, trigger_summary, batch.focal_x_spectrum);
}

RootInspectSummary inspect_root_file(const fs::path& root_path) {
    if (!fs::exists(root_path)) {
        throw std::runtime_error("ROOT file does not exist: " + root_path.string());
    }
    std::unique_ptr<TFile> f(TFile::Open(root_path.string().c_str(), "READ"));
    if (!f || f->IsZombie()) {
        throw std::runtime_error("cannot open ROOT file: " + root_path.string());
    }
    RootInspectSummary sum{};
    sum.file = root_path.string();
    sum.bytes = fs::file_size(root_path);

    auto* t = dynamic_cast<TTree*>(f->Get("tree"));
    if (t) {
        sum.has_tree = true;
        sum.entries = static_cast<std::uint64_t>(t->GetEntries());
        sum.has_tracks_branch = (t->GetBranch("track_x") != nullptr);
        sum.has_raw_hits_branch = (t->GetBranch("raw_fem_id") != nullptr);
        sum.has_signals_branch = (t->GetBranch("signal_category") != nullptr);
        sum.has_plane_hits_branch = (t->GetBranch("hit_plane") != nullptr);
        sum.has_clusters_branch = (t->GetBranch("cluster_plane") != nullptr);
        sum.has_kinematics_branch = (t->GetBranch("grp") != nullptr);
    }

    sum.has_focal_x_hist = (dynamic_cast<TH1*>(f->Get("focal_x")) != nullptr);
    sum.has_hist_dir = (f->GetDirectory("hist") != nullptr);
    if (auto* p = dynamic_cast<TObjString*>(f->Get("gr_meta"))) {
        sum.has_gr_meta = true;
        sum.meta_json = p->GetString().Data();
        sum.run = extract_json_u64_field(sum.meta_json, "run");
        sum.schema_version = extract_json_string_field(sum.meta_json, "schema_version");
        sum.save_detail = extract_json_string_field(sum.meta_json, "save_detail");
        const auto integ_pos = sum.meta_json.find("\"input_integrity\":");
        if (integ_pos != std::string::npos) {
            const std::string integ_sub = sum.meta_json.substr(integ_pos);
            if (auto c = extract_json_bool_field(integ_sub, "complete"); c.has_value() && !*c) {
                sum.input_incomplete = true;
            }
            if (auto s = extract_json_bool_field(integ_sub, "salvaged"); s.has_value() && *s) {
                sum.input_salvaged = true;
            }
            sum.salvage_reason = extract_json_string_field(integ_sub, "reason");
        }
    }
    if (t && sum.run == 0 && t->GetEntries() > 0) {
        TBranch* br = t->GetBranch("run");
        TLeaf* lf = t->GetLeaf("run");
        if (br && lf) {
            br->GetEntry(0);
            const auto v = lf->GetValueLong64();
            if (v > 0) sum.run = static_cast<std::uint64_t>(v);
        }
    }
    f->Close();
    return sum;
}

} // namespace gr
