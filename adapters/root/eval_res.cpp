#include "gr/api.hpp"
#include "gr/endian.hpp"
#include "gr/pipeline.hpp"
#include "gr/root_sink.hpp"
#include "gr/storage.hpp"

#include <TBranch.h>
#include <TCanvas.h>
#include <TColor.h>
#include <TError.h>
#include <TF1.h>
#include <TFile.h>
#include <TFitResult.h>
#include <TFitResultPtr.h>
#include <TH1D.h>
#include <TH2D.h>
#include <TLeaf.h>
#include <TLine.h>
#include <TObjArray.h>
#include <TObjString.h>
#include <TPaveText.h>
#include <TROOT.h>
#include <TStyle.h>
#include <TTree.h>
#include <TVirtualPad.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace gr {
namespace {

constexpr double kDegToRad = detail_math::kDegToRad;

std::uint64_t extract_u64(const std::string& json, const std::string& key) {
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

std::optional<bool> extract_bool(const std::string& json, const std::string& key) {
    const std::string pat = "\"" + key + "\":";
    const auto p = json.find(pat);
    if (p == std::string::npos) return std::nullopt;
    std::size_t pos = p + pat.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
    if (json.compare(pos, 4, "true") == 0) return true;
    if (json.compare(pos, 5, "false") == 0) return false;
    return std::nullopt;
}

std::optional<double> extract_double(const std::string& json, const std::string& key) {
    const std::string pat = "\"" + key + "\":";
    const auto p = json.find(pat);
    if (p == std::string::npos) return std::nullopt;
    std::size_t pos = p + pat.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
    std::size_t end = pos;
    while (end < json.size() &&
           ((json[end] >= '0' && json[end] <= '9') || json[end] == '-' || json[end] == '+' ||
            json[end] == '.' || json[end] == 'e' || json[end] == 'E')) {
        ++end;
    }
    if (end == pos) return std::nullopt;
    try {
        std::size_t parsed = 0;
        const std::string sub = json.substr(pos, end - pos);
        const double v = std::stod(sub, &parsed);
        if (parsed == sub.size() && std::isfinite(v)) return v;
    } catch (...) {
    }
    return std::nullopt;
}

std::string extract_str(const std::string& json, const std::string& key) {
    const std::string pat = "\"" + key + "\":\"";
    const auto p = json.find(pat);
    if (p == std::string::npos) return {};
    std::size_t pos = p + pat.size();
    std::string out;
    while (pos < json.size() && json[pos] != '"') {
        if (json[pos] == '\\' && pos + 1 < json.size()) ++pos;
        out.push_back(json[pos++]);
    }
    return out;
}

struct MetaGates {
    std::optional<double> thx_min_deg{};
    std::optional<double> thx_max_deg{};
    std::optional<double> y_proj_z_mm{};
    std::optional<double> y_min_mm{};
    std::optional<double> y_max_mm{};
    std::optional<double> kev_per_mm{};
    std::optional<double> x_min_mm{};
    std::optional<double> x_max_mm{};
};

struct EvalTrack {
    double x_mm{0.0};
    double y_mm{0.0};
    double thx_deg{0.0};
    double b_slope{0.0};
    std::uint64_t event{0};
};

struct LoadedEvalTracks {
    std::uint64_t run{0};
    std::string source_kind{};
    std::uint64_t total_events{0};
    MetaGates meta_gates{};
    std::vector<EvalTrack> tracks;
};

bool is_root_input_file(const fs::path& input_path) {
    std::ifstream in(input_path, std::ios::binary);
    if (!in) {
        throw std::runtime_error("input file not found or unreadable: " + input_path.string());
    }
    std::array<char, 4> m{};
    in.read(m.data(), 4);
    if (in.gcount() >= 4 && m[0] == 'r' && m[1] == 'o' && m[2] == 'o' && m[3] == 't') {
        return true;
    }
    return input_path.extension() == ".root";
}

std::string detect_non_root_source_kind(const fs::path& input_path) {
    std::ifstream in(input_path, std::ios::binary);
    if (!in) {
        throw std::runtime_error("cannot open input file: " + input_path.string());
    }
    std::array<std::uint8_t, 8> hdr{};
    in.read(reinterpret_cast<char*>(hdr.data()), 8);
    const auto got = static_cast<std::size_t>(in.gcount());
    if (got >= 4 && hdr[0] == 'B' && hdr[1] == 'L' && hdr[2] == 'D' && hdr[3] == '1') {
        throw std::runtime_error("BLD1 (.bld) input is not supported in gr-decode v2: " +
                                 input_path.string());
    }
    if (got == 8 && read_le<std::uint64_t>(hdr, 0) == magic64_le("GRD1\x0d\x0a\x1a\x0a")) {
        return "grd";
    }
    if (got == 8 && read_le<std::uint64_t>(hdr, 0) == magic64_le("GRRAW001")) {
        return "grraw";
    }
    const std::string ext = input_path.extension().string();
    if (ext == ".bld") {
        throw std::runtime_error("BLD1 (.bld) input is not supported in gr-decode v2: " +
                                 input_path.string());
    }
    if (ext == ".grd") return "grd";
    if (ext == ".grraw") return "grraw";
    return "dat";
}

std::string resolve_plot_format(const fs::path& plot_path) {
    std::string ext = plot_path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    if (ext == ".pdf") return "pdf";
    if (ext == ".png") return "png";
    if (ext == ".svg") return "svg";
    throw std::invalid_argument(
        "unsupported --plot extension '" + plot_path.filename().string() +
        "' (expected .pdf, .png, or .svg)");
}

LoadedEvalTracks load_root_tracks_for_eval(const EvalOptions& opts) {
    const fs::path& input_path = opts.input_path;
    if (!fs::exists(input_path)) {
        throw std::runtime_error("input file not found: " + input_path.string());
    }
    std::unique_ptr<TFile> f(TFile::Open(input_path.string().c_str(), "READ"));
    if (!f || f->IsZombie()) {
        throw std::runtime_error("cannot open ROOT file: " + input_path.string());
    }

    LoadedEvalTracks out{};
    out.source_kind = "root";
    if (auto* m = dynamic_cast<TObjString*>(f->Get("gr_meta"))) {
        const std::string meta_str = m->GetString().Data();
        out.run = extract_u64(meta_str, "run");
        const auto integ_pos = meta_str.find("\"input_integrity\":");
        if (integ_pos == std::string::npos) {
            std::cerr << "[WARN] gr-decode eval: 'gr_meta' lacks 'input_integrity' "
                         "(input completeness undetermined).\n";
        } else {
            const std::string integ_sub = meta_str.substr(integ_pos);
            const auto comp = extract_bool(integ_sub, "complete");
            const auto salv = extract_bool(integ_sub, "salvaged");
            if ((comp.has_value() && !*comp) || (salv.has_value() && *salv)) {
                const std::string reason = extract_str(integ_sub, "reason");
                throw std::runtime_error(
                    "refusing to evaluate salvaged/incomplete ROOT file '" + input_path.string() + "'" +
                    (reason.empty() ? "" : " (reason: " + reason + ")") +
                    "; pass an intact run");
            }
        }
        const auto gates_pos = meta_str.find("\"gates\":");
        if (gates_pos != std::string::npos) {
            const std::string gsub = meta_str.substr(gates_pos);
            out.meta_gates.thx_min_deg = extract_double(gsub, "thx_min_deg");
            out.meta_gates.thx_max_deg = extract_double(gsub, "thx_max_deg");
            out.meta_gates.y_proj_z_mm = extract_double(gsub, "y_proj_z_mm");
            out.meta_gates.y_min_mm = extract_double(gsub, "y_min_mm");
            out.meta_gates.y_max_mm = extract_double(gsub, "y_max_mm");
            out.meta_gates.kev_per_mm = extract_double(gsub, "kev_per_mm");
        }
        const auto fx_pos = meta_str.find("\"focal_x_axis\":");
        if (fx_pos != std::string::npos) {
            const std::string fsub = meta_str.substr(fx_pos);
            out.meta_gates.x_min_mm = extract_double(fsub, "min");
            out.meta_gates.x_max_mm = extract_double(fsub, "max");
        }
    } else {
        std::cerr << "[WARN] gr-decode eval: missing 'gr_meta' in '" << input_path.string()
                  << "' (input completeness undetermined).\n";
    }

    auto* t = dynamic_cast<TTree*>(f->Get("tree"));
    if (!t) {
        throw std::runtime_error("missing TTree 'tree' in " + input_path.string());
    }

    const bool has_unified_branches =
        t->GetBranch("good_fit") && t->GetBranch("grx") && t->GetBranch("gry") &&
        t->GetBranch("grthx") && t->GetBranch("grthy");
    if (!has_unified_branches) {
        throw std::runtime_error(
            "TTree 'tree' in '" + input_path.string() +
            "' lacks unified gr-decode v2 branches (good_fit, grx, gry, grthx, grthy)");
    }

    const Long64_t nentries = t->GetEntries();
    if (nentries < 0) {
        throw std::runtime_error(
            "TTree 'tree' in '" + input_path.string() + "' has negative entry count (" +
            std::to_string(nentries) + ")");
    }
    out.total_events = static_cast<std::uint64_t>(nentries);

    auto validate_scalar_branch = [&](const char* bname, const char* expected_type) -> TBranch* {
        TBranch* br = t->GetBranch(bname);
        if (!br) {
            throw std::runtime_error(
                "missing branch '" + std::string(bname) + "' in TTree 'tree' of '" +
                input_path.string() + "'");
        }
        if (br->GetNleaves() != 1) {
            throw std::runtime_error(
                "branch '" + std::string(bname) + "' in '" + input_path.string() +
                "' must have exactly 1 leaf (got " + std::to_string(br->GetNleaves()) + ")");
        }
        auto* leaves = br->GetListOfLeaves();
        auto* lf = (leaves && leaves->GetEntries() == 1)
                       ? dynamic_cast<TLeaf*>(leaves->At(0))
                       : nullptr;
        if (!lf) {
            throw std::runtime_error(
                "branch '" + std::string(bname) + "' in '" + input_path.string() +
                "' is missing its leaf descriptor");
        }
        if (lf->GetLeafCount() != nullptr) {
            throw std::runtime_error(
                "branch '" + std::string(bname) + "' in '" + input_path.string() +
                "' must be scalar, not a variable-length array");
        }
        if (lf->GetLenStatic() != 1) {
            throw std::runtime_error(
                "branch '" + std::string(bname) + "' in '" + input_path.string() +
                "' must be scalar (got array length " + std::to_string(lf->GetLenStatic()) + ")");
        }
        const char* tname = lf->GetTypeName();
        if (!tname || std::strcmp(tname, expected_type) != 0) {
            throw std::runtime_error(
                "branch '" + std::string(bname) + "' in '" + input_path.string() +
                "' has unexpected type '" + std::string(tname ? tname : "unknown") +
                "' (expected '" + expected_type + "')");
        }
        if (br->GetEntries() != nentries) {
            throw std::runtime_error(
                "branch '" + std::string(bname) + "' in '" + input_path.string() +
                "' entry count (" + std::to_string(br->GetEntries()) +
                ") does not match tree entry count (" + std::to_string(nentries) + ")");
        }
        return br;
    };

    TBranch* b_good_fit = validate_scalar_branch("good_fit", "Bool_t");
    TBranch* b_grx = validate_scalar_branch("grx", "Double_t");
    TBranch* b_gry = validate_scalar_branch("gry", "Double_t");
    TBranch* b_grthx = validate_scalar_branch("grthx", "Double_t");
    TBranch* b_grthy = validate_scalar_branch("grthy", "Double_t");
    TBranch* brun = t->GetBranch("run") ? validate_scalar_branch("run", "UInt_t") : nullptr;

    out.tracks.reserve(static_cast<std::size_t>(out.total_events));

    t->SetBranchStatus("*", 0);
    t->SetBranchStatus("good_fit", 1);
    t->SetBranchStatus("grx", 1);
    t->SetBranchStatus("gry", 1);
    t->SetBranchStatus("grthx", 1);
    t->SetBranchStatus("grthy", 1);
    if (brun) t->SetBranchStatus("run", 1);

    auto bind_branch = [&](const char* bname, void* addr) {
        const Int_t rc = t->SetBranchAddress(bname, addr);
        if (rc < 0) {
            throw std::runtime_error(
                "SetBranchAddress failed for branch '" + std::string(bname) +
                "' in '" + input_path.string() + "' (rc=" + std::to_string(rc) + ")");
        }
    };

    UInt_t run_u32 = 0;
    Bool_t good_fit = false;
    Double_t grx = 0.0, gry = 0.0, grthx = 0.0, grthy = 0.0;
    if (brun) bind_branch("run", &run_u32);
    bind_branch("good_fit", &good_fit);
    bind_branch("grx", &grx);
    bind_branch("gry", &gry);
    bind_branch("grthx", &grthx);
    bind_branch("grthy", &grthy);

    // Read run once before the event loop (not on every event)
    if (out.run == 0 && brun && nentries > 0) {
        if (t->LoadTree(0) < 0 || brun->GetEntry(0) <= 0) {
            throw std::runtime_error(
                "failed reading branch 'run' at entry 0 in '" + input_path.string() + "'");
        }
        out.run = run_u32;
    }

    double eff_y_proj_z_mm = 0.0;
    if (out.meta_gates.y_proj_z_mm) eff_y_proj_z_mm = *out.meta_gates.y_proj_z_mm;
    if (opts.calib_defaults.has_value()) eff_y_proj_z_mm = opts.calib_defaults->y_proj_z_mm;
    if (opts.y_proj_z_mm) eff_y_proj_z_mm = *opts.y_proj_z_mm;

    t->SetCacheSize(32 * 1024 * 1024);
    t->AddBranchToCache("good_fit", kTRUE);
    t->AddBranchToCache("grx", kTRUE);
    t->AddBranchToCache("gry", kTRUE);
    t->AddBranchToCache("grthx", kTRUE);
    t->AddBranchToCache("grthy", kTRUE);
    t->StopCacheLearningPhase();

    for (Long64_t ev = 0; ev < nentries; ++ev) {
        if (t->LoadTree(ev) < 0) {
            throw std::runtime_error(
                "failed loading TTree entry " + std::to_string(ev) +
                " in '" + input_path.string() + "'");
        }
        const Int_t nb_gf = b_good_fit->GetEntry(ev);
        if (nb_gf <= 0) {
            throw std::runtime_error(
                "failed reading branch 'good_fit' at entry " + std::to_string(ev) +
                " in '" + input_path.string() + "' (GetEntry returned " +
                std::to_string(nb_gf) + ")");
        }
        if (!good_fit) continue;
        const Int_t nb_x = b_grx->GetEntry(ev);
        const Int_t nb_y = b_gry->GetEntry(ev);
        const Int_t nb_thx = b_grthx->GetEntry(ev);
        const Int_t nb_thy = b_grthy->GetEntry(ev);
        if (nb_x <= 0 || nb_y <= 0 || nb_thx <= 0 || nb_thy <= 0) {
            throw std::runtime_error(
                "failed reading track branch at entry " + std::to_string(ev) +
                " in '" + input_path.string() + "'");
        }
        if (!std::isfinite(grx) || !std::isfinite(gry) ||
            !std::isfinite(grthx) || !std::isfinite(grthy)) {
            continue;
        }
        double b_slope = 0.0;
        if (eff_y_proj_z_mm != 0.0) {
            b_slope = std::tan(grthy * kDegToRad);
            if (!std::isfinite(b_slope)) continue;
        }
        out.tracks.push_back(EvalTrack{grx, gry, grthx, b_slope, static_cast<std::uint64_t>(ev)});
    }

    f->Close();
    return out;
}

LoadedEvalTracks load_direct_tracks_for_eval(const EvalOptions& opts) {
    if (!opts.direct_calib.has_value()) {
        throw std::invalid_argument(
            "direct evaluation of '" + opts.input_path.string() +
            "' requires calibration (pass --calib <dir|conf>, set GR_CALIB, "
            "or run 'gr-decode config set-calib <dir|conf>')");
    }
    const DetectorCalib& calib = *opts.direct_calib;
    LoadedEvalTracks out{};
    out.source_kind = detect_non_root_source_kind(opts.input_path);

    EventBuilderOptions eb_opts = slicing_options(calib);
    PipelineOptions popts = opts.calib_defaults.value_or(PipelineOptions{});
    popts.allow_run_mismatch = true;
    popts.enable_spectrum = false;
    popts.prune = OutputPruneOptions{true, true, true, true};

    std::uint64_t event = 0;
    const auto sres = run_streaming_pipeline(
        opts.input_path,
        calib,
        eb_opts,
        popts,
        2048,
        [&](const EventBatch& mb) {
            for (std::size_t i = 0; i < mb.num_events(); ++i, ++event) {
                const Track* best = select_best_track(mb.event_tracks(i));
                if (!best) continue;
                const double thx = best->thx_deg();
                if (std::isfinite(best->x_mm) && std::isfinite(best->y_mm) &&
                    std::isfinite(thx) && std::isfinite(best->b_slope)) {
                    out.tracks.push_back(EvalTrack{best->x_mm, best->y_mm, thx, best->b_slope, event});
                }
            }
        },
        false);

    if (!sres.container.index_complete || sres.container.salvaged) {
        throw std::runtime_error(
            "refusing to evaluate incomplete/salvaged input '" + opts.input_path.string() + "'" +
            (sres.container.salvage_reason.empty() ? "" : " (reason: " + sres.container.salvage_reason + ")") +
            "; pass an intact run");
    }

    out.run = sres.provenance.run;
    out.total_events = sres.provenance.stats.input_events;
    if (out.run != 0 && !calib.is_run_applicable(out.run)) {
        std::cerr << "[WARN] Run number mismatch: input run " << out.run
                  << " is outside calibration '" << calib.calib_id
                  << "' runs [" << calib.applicable_runs_string()
                  << "]; continuing.\n";
    }
    return out;
}

std::optional<std::array<double, 3>> solve_linear_3x3(std::array<std::array<double, 4>, 3> a) noexcept {
    for (std::size_t col = 0; col < 3; ++col) {
        std::size_t piv = col;
        for (std::size_t r = col + 1; r < 3; ++r) {
            if (std::abs(a[r][col]) > std::abs(a[piv][col])) piv = r;
        }
        if (std::abs(a[piv][col]) < 1e-18) return std::nullopt;
        if (piv != col) std::swap(a[col], a[piv]);
        const double div = a[col][col];
        for (std::size_t j = col; j < 4; ++j) a[col][j] /= div;
        for (std::size_t r = 0; r < 3; ++r) {
            if (r == col) continue;
            const double fac = a[r][col];
            for (std::size_t j = col; j < 4; ++j) a[r][j] -= fac * a[col][j];
        }
    }
    return std::array<double, 3>{a[0][3], a[1][3], a[2][3]};
}

double find_peak_center_in_window(const std::vector<double>& xs, double x_min, double x_max) {
    const double span = x_max - x_min;
    const std::size_t nbins =
        static_cast<std::size_t>(std::clamp<long>(std::lround(span), 10L, 10000L));
    const double bw = span / static_cast<double>(nbins);
    std::vector<std::size_t> bins(nbins, 0);
    for (double xv : xs) {
        if (xv >= x_min && xv < x_max) {
            const auto idx = static_cast<std::size_t>(std::floor((xv - x_min) / bw));
            if (idx < nbins) ++bins[idx];
        }
    }
    std::size_t best_idx = 0;
    for (std::size_t i = 1; i < nbins; ++i) {
        if (bins[i] > bins[best_idx]) best_idx = i;
    }
    return x_min + (static_cast<double>(best_idx) + 0.5) * bw;
}

std::pair<double, double> auto_fit_aberration(
    const std::vector<std::pair<double, double>>& y_gated_xthx,
    double thx_min_deg,
    double thx_max_deg,
    double x_min,
    double x_max,
    double c1,
    double c2) {
    std::vector<std::pair<double, double>> in_gate;
    in_gate.reserve(y_gated_xthx.size());
    for (const auto& [x, thx] : y_gated_xthx) {
        if (thx > thx_min_deg && thx < thx_max_deg) in_gate.emplace_back(x, thx);
    }
    if (in_gate.size() < 15) throw std::runtime_error("insufficient tracks for auto-correction");

    std::vector<double> x_corrs(in_gate.size());
    std::vector<std::pair<double, double>> sel;
    sel.reserve(in_gate.size());

    double half_win = std::min(12.0, 0.5 * (x_max - x_min));
    for (int iter = 0; iter < 3; ++iter) {
        for (std::size_t i = 0; i < in_gate.size(); ++i) {
            const double th = in_gate[i].second;
            x_corrs[i] = in_gate[i].first + c1 * th + c2 * (th * th);
        }
        const double peak_x = find_peak_center_in_window(x_corrs, x_min, x_max);

        sel.clear();
        for (std::size_t i = 0; i < in_gate.size(); ++i) {
            if (x_corrs[i] >= x_min && x_corrs[i] <= x_max &&
                std::abs(x_corrs[i] - peak_x) <= half_win) {
                sel.emplace_back(x_corrs[i], in_gate[i].second);
            }
        }
        if (sel.size() < 15) throw std::runtime_error("insufficient peak tracks for auto-correction");

        const double n = static_cast<double>(sel.size());
        double th_sum = 0.0;
        for (const auto& [xc, th] : sel) {
            (void)xc;
            th_sum += th;
        }
        const double th_mean = th_sum / n;

        double s01 = 0.0, s02 = 0.0, s12 = 0.0, s22 = 0.0;
        double y0 = 0.0, y1 = 0.0, y2 = 0.0;
        for (const auto& [xc, th] : sel) {
            const double dth = th - th_mean;
            const double dth2 = dth * dth;
            s01 += dth;
            s02 += dth2;
            s12 += dth * dth2;
            s22 += dth2 * dth2;
            y0 += xc;
            y1 += xc * dth;
            y2 += xc * dth2;
        }

        const auto sol = solve_linear_3x3({{
            {n, s01, s02, y0},
            {s01, s02, s12, y1},
            {s02, s12, s22, y2},
        }});
        if (sol) {
            const double b0 = (*sol)[0];
            const double b1 = (*sol)[1];
            const double b2 = (*sol)[2];
            c1 = c1 - b1 + 2.0 * b2 * th_mean;
            c2 = c2 - b2;
            double resid_var = 0.0;
            for (const auto& [xc, th] : sel) {
                const double dth = th - th_mean;
                const double r = xc - (b0 + b1 * dth + b2 * (dth * dth));
                resid_var += r * r;
            }
            const double rms = std::sqrt(std::max(resid_var / n, 1e-6));
            const double upper = std::min(10.0, 0.5 * (x_max - x_min));
            half_win = std::clamp(3.0 * rms, std::min(3.5, upper), upper);
        } else if (s02 > 1e-18) {
            c1 -= (y1 / s02);
            break;
        } else {
            throw std::runtime_error("no angular spread for auto-correction");
        }
    }
    return {c1, c2};
}

std::string iso8601_now() {
    const std::time_t now = std::time(nullptr);
    std::tm lt{};
    localtime_r(&now, &lt);
    char buf[64]{};
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S%z", &lt);
    std::string s(buf);
    if (s.size() >= 5 && (s[s.size() - 5] == '+' || s[s.size() - 5] == '-')) {
        s.insert(s.size() - 2, ":");
    }
    return s;
}

} // namespace

EvalResult evaluate_resolution(const EvalOptions& opts, std::ostream& report_out) {
    gROOT->SetBatch(kTRUE);
    gErrorIgnoreLevel = kWarning;

    if (opts.input_path.empty()) {
        throw std::invalid_argument("missing input file path for eval");
    }

    // Validate output paths up front before running potentially expensive streaming reconstruction.
    std::string plot_fmt;
    if (!opts.out_plot.empty()) {
        plot_fmt = resolve_plot_format(opts.out_plot);
        verify_output_path_safety(opts.out_plot, opts.input_path, opts.allow_overwrite);
    }
    if (!opts.log_file.empty() && fs::exists(opts.log_file) && fs::exists(opts.input_path)) {
        std::error_code ec;
        if (fs::equivalent(opts.log_file, opts.input_path, ec) || ec) {
            throw std::runtime_error(
                "refusing to append --log to the input file: " + opts.log_file.string());
        }
    }

    const std::string header =
        "timestamp\trun\tentries\tpeak_x_mm\tsigma_mm\tfwhm_mm\tfwhm_kev\tc1\tc2\tfile\t"
        "fit_method\tfit_status\tfit_entries\tfwhm_error_kev\tcorrection_sample\tkev_per_mm\t"
        "thx_min_deg\tthx_max_deg\ty_min_mm\ty_max_mm\ty_proj_z_mm\tx_min_mm\tx_max_mm";
    if (!opts.log_file.empty() && fs::exists(opts.log_file) && fs::file_size(opts.log_file)) {
        std::ifstream log(opts.log_file);
        std::string first;
        if (!std::getline(log, first) || first != header) {
            throw std::runtime_error("incompatible TSV header; use a new --log path");
        }
    }
    if (!opts.log_file.empty() && !opts.out_plot.empty() &&
        fs::weakly_canonical(opts.log_file) == fs::weakly_canonical(opts.out_plot)) {
        throw std::invalid_argument("--log and --plot need different paths");
    }

    const LoadedEvalTracks loaded = is_root_input_file(opts.input_path)
                                        ? load_root_tracks_for_eval(opts)
                                        : load_direct_tracks_for_eval(opts);

    // Resolve gates in priority order: built-in unrestricted -> gr_meta -> --calib -> CLI flags
    double thx_min_deg = -45.0;
    double thx_max_deg = 45.0;
    double y_proj_z_mm = 0.0;
    double y_min_mm = -1000.0;
    double y_max_mm = 1000.0;
    double x_min_mm = -600.0;
    double x_max_mm = 600.0;
    double kev_per_mm = 34.6;

    if (loaded.meta_gates.thx_min_deg) thx_min_deg = *loaded.meta_gates.thx_min_deg;
    if (loaded.meta_gates.thx_max_deg) thx_max_deg = *loaded.meta_gates.thx_max_deg;
    if (loaded.meta_gates.y_proj_z_mm) y_proj_z_mm = *loaded.meta_gates.y_proj_z_mm;
    if (loaded.meta_gates.y_min_mm) y_min_mm = *loaded.meta_gates.y_min_mm;
    if (loaded.meta_gates.y_max_mm) y_max_mm = *loaded.meta_gates.y_max_mm;
    if (loaded.meta_gates.x_min_mm) x_min_mm = *loaded.meta_gates.x_min_mm;
    if (loaded.meta_gates.x_max_mm) x_max_mm = *loaded.meta_gates.x_max_mm;
    if (loaded.meta_gates.kev_per_mm) kev_per_mm = *loaded.meta_gates.kev_per_mm;

    if (opts.calib_defaults.has_value()) {
        thx_min_deg = opts.calib_defaults->thx_min_deg;
        thx_max_deg = opts.calib_defaults->thx_max_deg;
        y_proj_z_mm = opts.calib_defaults->y_proj_z_mm;
        y_min_mm = opts.calib_defaults->y_min_mm;
        y_max_mm = opts.calib_defaults->y_max_mm;
        x_min_mm = opts.calib_defaults->hist.focal_x_mm.min;
        x_max_mm = opts.calib_defaults->hist.focal_x_mm.max;
        kev_per_mm = opts.calib_defaults->kev_per_mm;
    }

    if (opts.thx_min_deg) thx_min_deg = *opts.thx_min_deg;
    if (opts.thx_max_deg) thx_max_deg = *opts.thx_max_deg;
    if (opts.y_proj_z_mm) y_proj_z_mm = *opts.y_proj_z_mm;
    if (opts.y_min_mm) y_min_mm = *opts.y_min_mm;
    if (opts.y_max_mm) y_max_mm = *opts.y_max_mm;
    if (opts.x_min_mm) x_min_mm = *opts.x_min_mm;
    if (opts.x_max_mm) x_max_mm = *opts.x_max_mm;
    if (opts.kev_per_mm) kev_per_mm = *opts.kev_per_mm;

    if (!(thx_min_deg < thx_max_deg)) {
        throw std::invalid_argument("horizontal angle gate requires thx_min_deg < thx_max_deg");
    }
    if (!(y_min_mm < y_max_mm)) {
        throw std::invalid_argument("vertical gate requires y_min < y_max");
    }
    if (!(x_min_mm < x_max_mm)) {
        throw std::invalid_argument("peak search window requires x_min < x_max");
    }
    if (!(kev_per_mm > 0.0)) {
        throw std::invalid_argument("kev_per_mm must be > 0");
    }

    std::vector<std::pair<double, double>> training;
    std::vector<std::pair<double, double>> y_gated_xthx;
    y_gated_xthx.reserve(loaded.tracks.size());
    for (const auto& trk : loaded.tracks) {
        const double y_proj = (y_proj_z_mm == 0.0) ? trk.y_mm : (trk.y_mm + y_proj_z_mm * trk.b_slope);
        if (y_proj > y_min_mm && y_proj < y_max_mm) {
            if (opts.holdout && trk.event % 5 != 4) {
                if (opts.auto_corr) training.emplace_back(trk.x_mm, trk.thx_deg);
            } else {
                y_gated_xthx.emplace_back(trk.x_mm, trk.thx_deg);
            }
        }
    }

    double c1 = opts.c1;
    double c2 = opts.c2;
    if (opts.auto_corr) {
        std::tie(c1, c2) = auto_fit_aberration(
            opts.holdout ? training : y_gated_xthx, thx_min_deg, thx_max_deg, x_min_mm, x_max_mm, c1, c2);
    }

    const int x_nbins = static_cast<int>(std::clamp<long>(std::lround(x_max_mm - x_min_mm), 10L, 10000L));
    const double x_bw = (x_max_mm - x_min_mm) / static_cast<double>(x_nbins);
    std::ostringstream hx_title;
    hx_title << std::defaultfloat << "Gated Focal-Plane Position;X_{corr} [mm];Counts / " << x_bw << " mm";
    TH1D hx("focal_x_eval", hx_title.str().c_str(), x_nbins, x_min_mm, x_max_mm);
    hx.SetDirectory(nullptr);

    for (const auto& [xv, th] : y_gated_xthx) {
        if (th > thx_min_deg && th < thx_max_deg) {
            const double xc = xv + c1 * th + c2 * (th * th);
            hx.Fill(xc);
        }
    }

    const auto in_range_entries = static_cast<std::int64_t>(std::llround(hx.Integral(1, x_nbins)));
    if (in_range_entries <= 0) {
        std::ostringstream msg;
        msg << "no tracks survived the Y and thx gates inside [" << x_min_mm << ", " << x_max_mm << "] mm";
        throw std::runtime_error(msg.str());
    }

    const int max_bin = hx.GetMaximumBin();
    const double maxx = hx.GetBinCenter(max_bin);
    const double fit_lo = std::max(x_min_mm, maxx - 10.0);
    const double fit_hi = std::min(x_max_mm, maxx + 10.0);

    std::uint64_t fit_entries = 0;
    int occupied = 0;
    for (int bin = 1; bin <= x_nbins; ++bin) {
        if (hx.GetBinCenter(bin) < fit_lo || hx.GetBinCenter(bin) > fit_hi) continue;
        fit_entries += static_cast<std::uint64_t>(hx.GetBinContent(bin));
        occupied += (hx.GetBinContent(bin) > 0);
    }
    if (occupied < 4) {
        throw std::runtime_error("fit_status=insufficient_bins (need >=4 occupied bins); FWHM unavailable");
    }

    auto valid = [&](const TFitResultPtr& r) {
        return r.Get() && r->Status() == 0 && r->IsValid() && r->CovMatrixStatus() >= 2 &&
               r->Ndf() > 0 && r->Parameter(0) > 0 && r->Parameter(1) >= fit_lo && r->Parameter(1) <= fit_hi &&
               std::abs(r->Parameter(2)) > 0 && std::abs(r->Parameter(2)) < fit_hi - fit_lo &&
               std::isfinite(r->ParError(2)) && r->ParError(2) > 0;
    };

    std::string method = "poisson";
    TFitResultPtr fit_res = hx.Fit("gaus", "LQ0S", "", fit_lo, fit_hi);
    if (!valid(fit_res)) {
        method = "chi2";
        fit_res = hx.Fit("gaus", "Q0S", "", fit_lo, fit_hi);
    }
    if (!valid(fit_res)) {
        throw std::runtime_error("fit_status=failed (Poisson and chi2); FWHM unavailable");
    }

    const double height = fit_res->Parameter(0);
    const double peak_x_mm = fit_res->Parameter(1);
    const double sigma_mm = std::abs(fit_res->Parameter(2));
    const double error_kev = 2.35 * fit_res->ParError(2) * kev_per_mm;
    const char* sample =
        opts.holdout ? (opts.auto_corr ? "holdout" : "holdout_fixed")
                     : (opts.auto_corr ? "in_sample" : "fixed");
    const double fwhm_mm = 2.35 * sigma_mm;
    const double fwhm_kev = fwhm_mm * kev_per_mm;

    report_out << "File:        " << opts.input_path.string()
               << " (." << loaded.source_kind << ")\n"
               << "Run:         " << loaded.run << '\n'
               << "Tracks:      " << in_range_entries << " gated / " << loaded.tracks.size()
               << " good_fit (thx in (" << std::defaultfloat << thx_min_deg << ", " << thx_max_deg
               << ") deg, Y+" << y_proj_z_mm << "*tan(thy) in (" << y_min_mm << ", " << y_max_mm
               << ") mm, X in [" << x_min_mm << ", " << x_max_mm << "] mm)\n"
               << std::fixed << std::setprecision(4)
               << "Aberration:  c1 = " << c1 << " mm/deg, c2 = " << c2 << " mm/deg^2"
               << (opts.auto_corr ? " (auto-corr)" : "") << '\n'
               << "Fit:         " << method << " status=0 entries=" << fit_entries << " sample=" << sample << '\n'
               << std::setprecision(3) << "Peak X [mm]: " << peak_x_mm << '\n'
               << std::setprecision(4) << "Sigma [mm]:  " << sigma_mm << '\n'
               << std::setprecision(4) << "FWHM [mm]:   " << fwhm_mm << '\n'
               << std::setprecision(2) << "FWHM [keV]:  " << fwhm_kev << " +/- " << error_kev
               << "  (at " << kev_per_mm << " keV/mm)\n";

    if (!opts.out_plot.empty()) {
        AtomicOutputFile staging(opts.out_plot, opts.allow_overwrite, opts.input_path);
        staging.close_descriptor_keep_temp();

        gStyle->SetOptStat(0);
        gStyle->SetPalette(kBird);

        const double x_win_lo = std::max(x_min_mm, maxx - 35.0);
        const double x_win_hi = std::min(x_max_mm, maxx + 35.0);
        const double th_span = std::clamp(thx_max_deg - thx_min_deg, 0.5, 20.0);
        const double th_plot_lo = (thx_max_deg - thx_min_deg > 25.0) ? -12.0 : (thx_min_deg - 1.2 * th_span);
        const double th_plot_hi = (thx_max_deg - thx_min_deg > 25.0) ? 12.0 : (thx_max_deg + 1.2 * th_span);

        std::ostringstream t2;
        t2 << "Run " << loaded.run << ": #theta_{x} vs Focal Position (Y-gated);X_{corr} [mm];#theta_{x} [deg]";
        TH2D h2("h2_xthx", t2.str().c_str(), 140, x_win_lo, x_win_hi, 100, th_plot_lo, th_plot_hi);
        h2.SetDirectory(nullptr);
        for (const auto& [xv, th] : y_gated_xthx) {
            const double xc = xv + c1 * th + c2 * (th * th);
            if (xc >= x_win_lo && xc < x_win_hi && th >= th_plot_lo && th < th_plot_hi) {
                h2.Fill(xc, th);
            }
        }

        TCanvas canvas("c_eval_res", "GR Focal-Plane Resolution", 1200, 540);
        canvas.Divide(2, 1);

        TVirtualPad* pad1 = canvas.cd(1);
        pad1->SetLeftMargin(0.12f);
        pad1->SetRightMargin(0.13f);
        pad1->SetBottomMargin(0.12f);
        h2.Draw("COLZ");
        TLine line_lo(x_win_lo, thx_min_deg, x_win_hi, thx_min_deg);
        TLine line_hi(x_win_lo, thx_max_deg, x_win_hi, thx_max_deg);
        for (TLine* ln : {&line_lo, &line_hi}) {
            ln->SetLineColor(kRed + 1);
            ln->SetLineStyle(2);
            ln->SetLineWidth(2);
            ln->Draw("SAME");
        }

        TVirtualPad* pad2 = canvas.cd(2);
        pad2->SetLeftMargin(0.12f);
        pad2->SetRightMargin(0.05f);
        pad2->SetBottomMargin(0.12f);

        std::unique_ptr<TH1D> hx_draw(static_cast<TH1D*>(hx.Clone("focal_x_eval_zoom")));
        hx_draw->SetDirectory(nullptr);
        std::ostringstream t1;
        t1 << std::defaultfloat
           << "Run " << loaded.run << ": focal_x (" << thx_min_deg << " < #theta_{x} < " << thx_max_deg
           << " deg);X_{corr} [mm];Counts / " << x_bw << " mm";
        hx_draw->SetTitle(t1.str().c_str());
        hx_draw->GetXaxis()->SetRangeUser(
            std::max(x_min_mm, maxx - 30.0), std::min(x_max_mm, maxx + 30.0));
        hx_draw->SetLineColor(kAzure + 2);
        hx_draw->SetFillColorAlpha(kAzure + 1, 0.25f);
        hx_draw->SetLineWidth(2);
        hx_draw->Draw("HIST");

        TF1 f_curve("f_eval_gaus", "gaus", fit_lo, fit_hi);
        f_curve.SetParameters(height, peak_x_mm, sigma_mm);
        f_curve.SetLineColor(kRed + 1);
        f_curve.SetLineWidth(3);
        f_curve.Draw("SAME");

        TPaveText box(0.52, 0.66, 0.93, 0.89, "NDC");
        box.SetBorderSize(1);
        box.SetFillColor(kWhite);
        box.SetTextAlign(12);
        box.SetTextFont(42);
        {
            std::ostringstream s;
            s << method << " status=0, n=" << fit_entries << " (" << sample << ")";
            box.AddText(s.str().c_str());
        }
        {
            std::ostringstream s;
            s << std::fixed << std::setprecision(2) << "Peak X = " << peak_x_mm << " mm";
            box.AddText(s.str().c_str());
        }
        {
            std::ostringstream s;
            s << std::fixed << std::setprecision(3) << "#sigma = " << sigma_mm << " mm";
            box.AddText(s.str().c_str());
        }
        {
            std::ostringstream s;
            s << std::fixed << std::setprecision(1) << "FWHM = " << fwhm_kev << " #pm " << error_kev << " keV";
            box.AddText(s.str().c_str());
        }
        {
            std::ostringstream s;
            s << std::fixed << std::setprecision(2) << "c1=" << c1 << " mm/deg, c2=" << c2 << " mm/deg^{2}";
            box.AddText(s.str().c_str());
        }
        box.Draw();

        canvas.Print(staging.temp_path().string().c_str(), plot_fmt.c_str());
        if (!fs::exists(staging.temp_path()) || fs::file_size(staging.temp_path()) == 0) {
            staging.abort();
            throw std::runtime_error("failed to write output plot: " + opts.out_plot.string());
        }
        staging.commit();
    }

    if (!opts.log_file.empty()) {
        if (!opts.log_file.parent_path().empty()) {
            std::error_code ec;
            fs::create_directories(opts.log_file.parent_path(), ec);
        }
        std::error_code sz_ec;
        const bool need_header =
            (!fs::exists(opts.log_file, sz_ec) || fs::file_size(opts.log_file, sz_ec) == 0);
        std::ofstream lf(opts.log_file, std::ios::app);
        if (!lf) {
            throw std::runtime_error("cannot open log file for append: " + opts.log_file.string());
        }
        if (need_header) {
            lf << header << '\n';
        }
        lf << iso8601_now()
           << '\t' << loaded.run
           << '\t' << in_range_entries
           << std::fixed << std::setprecision(4)
           << '\t' << peak_x_mm
           << '\t' << sigma_mm
           << '\t' << fwhm_mm
           << std::setprecision(2)
           << '\t' << fwhm_kev
           << std::setprecision(4)
           << '\t' << c1
           << '\t' << c2
           << '\t' << opts.input_path.string() << '\t' << method << "\t0\t" << fit_entries
           << std::defaultfloat << std::setprecision(17) << '\t' << error_kev << '\t' << sample
           << '\t' << kev_per_mm << '\t' << thx_min_deg << '\t' << thx_max_deg << '\t' << y_min_mm
           << '\t' << y_max_mm << '\t' << y_proj_z_mm << '\t' << x_min_mm << '\t' << x_max_mm << '\n';
        lf.close();
        if (!lf) throw std::runtime_error("failed writing evaluation log");
    }

    EvalResult res{};
    res.run = loaded.run;
    res.source_kind = loaded.source_kind;
    res.total_events = loaded.total_events;
    res.total_good_tracks = loaded.tracks.size();
    res.gated_entries = in_range_entries;
    res.thx_min_deg = thx_min_deg;
    res.thx_max_deg = thx_max_deg;
    res.y_proj_z_mm = y_proj_z_mm;
    res.y_min_mm = y_min_mm;
    res.y_max_mm = y_max_mm;
    res.x_min_mm = x_min_mm;
    res.x_max_mm = x_max_mm;
    res.kev_per_mm = kev_per_mm;
    res.c1 = c1;
    res.c2 = c2;
    res.peak_x_mm = peak_x_mm;
    res.sigma_mm = sigma_mm;
    res.fwhm_mm = fwhm_mm;
    res.fwhm_kev = fwhm_kev;
    res.fwhm_error_kev = error_kev;
    res.fit_method = method;
    res.fit_status = fit_res->Status();
    res.fit_entries = fit_entries;
    return res;
}

} // namespace gr
