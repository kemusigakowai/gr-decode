#include "gr/root_sink.hpp"
#include "gr/pipeline.hpp"
#include "gr/storage.hpp"
#include "synth_nestdaq.hpp"

#include <TBranch.h>
#include <TDirectory.h>
#include <TFile.h>
#include <TH1.h>
#include <TLeaf.h>
#include <TObjArray.h>
#include <TObjString.h>
#include <TTree.h>

#include <cmath>
#include <filesystem>
#include <iostream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

void check(bool ok, const std::string& msg) {
    if (!ok) throw std::runtime_error("test_root_eval failure: " + msg);
}

struct TempDir {
    fs::path path;
    explicit TempDir(const std::string& name) : path(fs::temp_directory_path() / name) {
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

bool same_f64_or_nan(double a, double b) noexcept {
    if (std::isnan(a) && std::isnan(b)) return true;
    return a == b;
}

void write_unified_root(const fs::path& in_path,
                        const fs::path& out_root,
                        const gr::CalibConfig& cfg,
                        gr::SaveDetail detail) {
    gr::PipelineOptions popts = cfg.pipeline_opts;
    popts.save_detail = detail;
    popts.allow_run_mismatch = true;
    popts.prune = {};

    gr::RootWriteOptions ropts{};
    ropts.allow_overwrite = true;
    ropts.source_input_path = in_path;
    ropts.detail = detail;
    ropts.pipeline_opts = popts;
    gr::RootOutputWriter writer(out_root, cfg.calib, ropts);

    const auto res = gr::run_streaming_pipeline(
        in_path, cfg.calib, gr::EventBuilderOptions{}, popts, 128,
        [&](const gr::EventBatch& mb) { writer.write_batch(mb); },
        false);
    writer.finalize(res.provenance, res.trigger_summary, res.focal_x_spectrum, res.container);
}

void assert_trees_bitwise_equal(const fs::path& a_path, const fs::path& b_path) {
    std::unique_ptr<TFile> fa(TFile::Open(a_path.string().c_str(), "READ"));
    std::unique_ptr<TFile> fb(TFile::Open(b_path.string().c_str(), "READ"));
    check(fa && !fa->IsZombie() && fb && !fb->IsZombie(), "open ROOT files for comparison");

    auto* ta = fa->Get<TTree>("tree");
    auto* tb = fb->Get<TTree>("tree");
    check(ta && tb, "both files contain TTree('tree')");
    check(ta->GetEntries() == tb->GetEntries(), "tree entry count match");

    auto* la = ta->GetListOfLeaves();
    auto* lb = tb->GetListOfLeaves();
    check(la && lb && la->GetEntries() == lb->GetEntries(), "leaf count match");

    for (Long64_t ev = 0; ev < ta->GetEntries(); ++ev) {
        ta->GetEntry(ev);
        tb->GetEntry(ev);
        for (int li = 0; li < la->GetEntries(); ++li) {
            auto* l1 = static_cast<TLeaf*>(la->At(li));
            auto* l2 = static_cast<TLeaf*>(lb->At(li));
            check(std::string(l1->GetName()) == std::string(l2->GetName()), "leaf name match");
            check(l1->GetLen() == l2->GetLen(),
                  std::string("leaf length match for ") + l1->GetName());
            for (int k = 0; k < l1->GetLen(); ++k) {
                const double v1 = l1->GetValue(k);
                const double v2 = l2->GetValue(k);
                check(same_f64_or_nan(v1, v2),
                      std::string("value mismatch on leaf ") + l1->GetName() +
                          " ev=" + std::to_string(ev));
            }
        }
    }
}

void assert_summary_has_no_vla(const fs::path& root_path) {
    std::unique_ptr<TFile> f(TFile::Open(root_path.string().c_str(), "READ"));
    check(f && !f->IsZombie(), "open summary root");
    auto* t = f->Get<TTree>("tree");
    check(t != nullptr, "summary tree present");
    auto* leaves = t->GetListOfLeaves();
    for (int i = 0; i < leaves->GetEntries(); ++i) {
        auto* lf = static_cast<TLeaf*>(leaves->At(i));
        check(lf->GetLeafCount() == nullptr,
              std::string("summary tree must have ZERO variable-length arrays, found: ") + lf->GetName());
    }
    check(t->GetBranch("grx") != nullptr && t->GetBranch("grthx") != nullptr &&
              t->GetBranch("good_fit") != nullptr && t->GetBranch("vdc_pos") != nullptr,
          "summary scalar & fixed-array branches present");
    check(t->GetBranch("track_x") == nullptr && t->GetBranch("nhit") == nullptr &&
              t->GetBranch("nraw") == nullptr,
          "summary excludes tracks/full branches");
}

void assert_full_relational_branches(const fs::path& root_path) {
    std::unique_ptr<TFile> f(TFile::Open(root_path.string().c_str(), "READ"));
    check(f && !f->IsZombie(), "open full root");
    auto* t = f->Get<TTree>("tree");
    check(t != nullptr, "full tree present");

    check(t->GetBranch("cluster_slope_ratio") != nullptr,
          "full tree has cluster_slope_ratio branch");
    check(t->GetBranch("cluster_angle") == nullptr,
          "full tree does not have legacy cluster_angle branch");
    check(t->GetBranch("track_cluster_index") != nullptr,
          "full tree has track_cluster_index branch");
    check(t->GetBranch("member_hit_index") != nullptr,
          "full tree has member_hit_index branch");

    auto* lf_ntrack = t->GetLeaf("ntrack");
    auto* lf_ncl = t->GetLeaf("ncluster");
    auto* lf_nmem = t->GetLeaf("nmember");
    auto* lf_nhit = t->GetLeaf("nhit");
    auto* lf_tcl = t->GetLeaf("track_cluster_index");
    auto* lf_mhi = t->GetLeaf("member_hit_index");
    auto* lf_cp = t->GetLeaf("cluster_plane");
    check(lf_ntrack && lf_ncl && lf_nmem && lf_nhit && lf_tcl && lf_mhi && lf_cp,
          "full tree relational leaves present");

    bool saw_track = false;
    bool saw_member = false;
    for (Long64_t ev = 0; ev < t->GetEntries(); ++ev) {
        t->GetEntry(ev);
        const int ntrack = static_cast<int>(lf_ntrack->GetValueLong64());
        const int ncluster = static_cast<int>(lf_ncl->GetValueLong64());
        const int nmember = static_cast<int>(lf_nmem->GetValueLong64());
        const int nhit = static_cast<int>(lf_nhit->GetValueLong64());

        check(lf_tcl->GetLen() == 4 * ntrack,
              "track_cluster_index length == 4 * ntrack at ev=" + std::to_string(ev));
        for (int i = 0; i < ntrack; ++i) {
            saw_track = true;
            for (int j = 0; j < 4; ++j) {
                const int idx = static_cast<int>(lf_tcl->GetValueLong64(4 * i + j));
                check(idx == -1 || (idx >= 0 && idx < ncluster),
                      "track_cluster_index out of range at ev=" + std::to_string(ev));
                if (idx >= 0) {
                    const int plane = static_cast<int>(lf_cp->GetValueLong64(idx));
                    check(plane == j,
                          "track_cluster_index plane mismatch at ev=" + std::to_string(ev));
                }
            }
        }

        check(lf_mhi->GetLen() == nmember,
              "member_hit_index length == nmember at ev=" + std::to_string(ev));
        for (int i = 0; i < nmember; ++i) {
            saw_member = true;
            const int hi = static_cast<int>(lf_mhi->GetValueLong64(i));
            check(hi >= 0 && hi < nhit,
                  "member_hit_index out of range at ev=" + std::to_string(ev));
        }
    }
    check(saw_track && saw_member,
          "full tree relational checks observed non-empty tracks and members");
}

void test_route_independence_schema_and_nan_draw() {
    TempDir td("gr_decode_test_root_eval");
    gr::synth::SynthCalibOptions copts{};
    copts.focal_dispersion_mm_per_pct = 218.51;
    copts.central_momentum_mev_c = 1000.0;
    copts.particle_mass_mev = 938.272;
    const auto cp = gr::synth::create_synth_calib_dir(td.path / "calib", copts);
    const auto cfg = gr::load_calib(cp.dir);

    gr::synth::SynthRunSpec spec{};
    spec.run = 9700;
    // Include pileup & missing-ref events so NaN values are present in grx/grthx/etc.!
    spec.events = gr::synth::make_synth_peak_events(250, 20.0, 1.2, 1.5, -0.25, 2026, true);
    const fs::path dat = td.path / "run9700.dat";
    const fs::path grd = td.path / "run9700.grd";
    gr::synth::write_file_bytes(dat, gr::synth::build_synth_physics_dat(spec, cfg.calib));
    gr::write_grd_from_nestdaq(dat, grd);

    // 1. Summary, Tracks, Full detail levels & route-independence (.dat -> .root == .dat -> .grd -> .root)
    for (gr::SaveDetail detail : {gr::SaveDetail::Summary, gr::SaveDetail::Tracks, gr::SaveDetail::Full}) {
        const std::string tag = gr::save_detail_name(detail);
        const fs::path r_dat = td.path / ("from_dat_" + tag + ".root");
        const fs::path r_grd = td.path / ("from_grd_" + tag + ".root");
        write_unified_root(dat, r_dat, cfg, detail);
        write_unified_root(grd, r_grd, cfg, detail);
        assert_trees_bitwise_equal(r_dat, r_grd);

        const auto info = gr::inspect_root_file(r_dat);
        check(info.has_tree && info.has_focal_x_hist && info.has_gr_meta,
              "required objects present in " + tag);
        check(info.entries == 250, "250 entries in " + tag);
        check(info.schema_version == "2.0", "schema 2.0");
        if (detail == gr::SaveDetail::Summary) {
            assert_summary_has_no_vla(r_dat);
        } else if (detail == gr::SaveDetail::Tracks) {
            check(info.has_tracks_branch && !info.has_raw_hits_branch,
                  "tracks detail has track_* but not raw_*");
        } else {
            check(info.has_tracks_branch && info.has_raw_hits_branch &&
                      info.has_signals_branch && info.has_plane_hits_branch && info.has_clusters_branch,
                  "full detail has all variable-length branches");
            assert_full_relational_branches(r_dat);
        }
    }

    // 2. NaN TTree::Draw() auto-range, mean, and inequality cut regression
    const fs::path r_sum = td.path / "from_dat_summary.root";
    {
        std::unique_ptr<TFile> f(TFile::Open(r_sum.string().c_str(), "READ"));
        auto* t = f->Get<TTree>("tree");
        Long64_t n_drawn = t->Draw("grx>>h_nan_test", "good_fit && grthx > -10 && grthx < 10", "goff");
        auto* h = dynamic_cast<TH1*>(gDirectory->Get("h_nan_test"));
        check(n_drawn > 100 && h != nullptr, "TTree::Draw with NaN rows succeeded");
        check(std::isfinite(h->GetMean()) && std::isfinite(h->GetRMS()),
              "TH1 mean/RMS are finite with NaN entries in tree");
        check(h->GetXaxis()->GetXmin() < 40.0 && h->GetXaxis()->GetXmax() > 0.0,
              "auto-range sane with NaN entries in tree");
        delete h;
    }

    // 3. eval exact match across .dat, .grd, .root (summary), and .root (--all-tracks)
    const fs::path r_trk = td.path / "from_dat_tracks.root";
    auto run_eval = [&](const fs::path& in, bool is_root, bool auto_corr, bool holdout) {
        gr::EvalOptions eopts{};
        eopts.input_path = in;
        if (!is_root) {
            eopts.direct_calib = cfg.calib;
            eopts.calib_defaults = cfg.pipeline_opts;
        }
        eopts.x_min_mm = -10.0;
        eopts.x_max_mm = 50.0;
        eopts.thx_min_deg = -10.0;
        eopts.thx_max_deg = 10.0;
        eopts.auto_corr = auto_corr;
        eopts.holdout = holdout;
        std::ostringstream os;
        return gr::evaluate_resolution(eopts, os);
    };

    const auto ev_dat = run_eval(dat, false, false, false);
    const auto ev_grd = run_eval(grd, false, false, false);
    const auto ev_sum = run_eval(r_sum, true, false, false);
    const auto ev_trk = run_eval(r_trk, true, false, false);

    check(ev_dat.gated_entries == ev_grd.gated_entries &&
              ev_dat.gated_entries == ev_sum.gated_entries &&
              ev_dat.gated_entries == ev_trk.gated_entries,
          "eval gated_entries identical across .dat / .grd / .root(summary) / .root(tracks)");
    if (!(std::abs(ev_dat.peak_x_mm - ev_sum.peak_x_mm) < 1e-6 &&
          std::abs(ev_grd.peak_x_mm - ev_trk.peak_x_mm) < 1e-6 &&
          std::abs(ev_dat.fwhm_kev - ev_trk.fwhm_kev) < 1e-6)) {
        std::cerr << "eval diff: dat=(" << ev_dat.peak_x_mm << "," << ev_dat.fwhm_kev << ") "
                  << "grd=(" << ev_grd.peak_x_mm << "," << ev_grd.fwhm_kev << ") "
                  << "sum=(" << ev_sum.peak_x_mm << "," << ev_sum.fwhm_kev << ") "
                  << "trk=(" << ev_trk.peak_x_mm << "," << ev_trk.fwhm_kev << ")\n";
        check(false, "eval peak & FWHM identical across all 4 input paths");
    }

    // 4. --auto-corr and --holdout in deg units recover injected aberration (c1=+1.5, c2=-0.25)
    const auto ev_ac = run_eval(r_sum, true, true, false);
    const auto ev_ho = run_eval(r_sum, true, true, true);
    check(std::abs(ev_ac.c1 - 1.5) < 0.5 && std::abs(ev_ac.c2 - (-0.25)) < 0.25,
          "auto-corr in deg recovered aberration coefficients");
    check(ev_ac.sigma_mm < ev_sum.sigma_mm,
          "auto-corr sharpened focal_x resolution");
    check(ev_ho.gated_entries > 0 && std::isfinite(ev_ho.fwhm_kev),
          "holdout auto-corr evaluation valid");
}

void test_eval_rejects_array_and_wrong_type_branches() {
    TempDir td("gr_decode_test_root_eval_h2");

    // 1. Array branch grx[2]/D must be rejected before reading
    const fs::path arr_root = td.path / "array_grx.root";
    {
        TFile f(arr_root.string().c_str(), "RECREATE");
        TTree t("tree", "bad array tree");
        Bool_t good_fit = true;
        Double_t grx[2]{1.0, 2.0};
        Double_t gry = 0.0, grthx = 0.0, grthy = 0.0;
        t.Branch("good_fit", &good_fit, "good_fit/O");
        t.Branch("grx", grx, "grx[2]/D");
        t.Branch("gry", &gry, "gry/D");
        t.Branch("grthx", &grthx, "grthx/D");
        t.Branch("grthy", &grthy, "grthy/D");
        t.Fill();
        t.Write();
        f.Close();
    }
    bool threw_arr = false;
    try {
        gr::EvalOptions eopts{};
        eopts.input_path = arr_root;
        std::ostringstream os;
        (void)gr::evaluate_resolution(eopts, os);
    } catch (const std::exception& ex) {
        threw_arr = true;
        check(std::string(ex.what()).find("grx") != std::string::npos,
              "array branch error names 'grx'");
    }
    check(threw_arr, "eval rejected grx[2]/D array branch");

    // 2. Wrong scalar type grx/F must be rejected before reading
    const fs::path type_root = td.path / "wrong_type_grx.root";
    {
        TFile f(type_root.string().c_str(), "RECREATE");
        TTree t("tree", "bad type tree");
        Bool_t good_fit = true;
        Float_t grx = 1.0f;
        Double_t gry = 0.0, grthx = 0.0, grthy = 0.0;
        t.Branch("good_fit", &good_fit, "good_fit/O");
        t.Branch("grx", &grx, "grx/F");
        t.Branch("gry", &gry, "gry/D");
        t.Branch("grthx", &grthx, "grthx/D");
        t.Branch("grthy", &grthy, "grthy/D");
        t.Fill();
        t.Write();
        f.Close();
    }
    bool threw_type = false;
    try {
        gr::EvalOptions eopts{};
        eopts.input_path = type_root;
        std::ostringstream os;
        (void)gr::evaluate_resolution(eopts, os);
    } catch (const std::exception& ex) {
        threw_type = true;
        check(std::string(ex.what()).find("grx") != std::string::npos,
              "wrong type error names 'grx'");
    }
    check(threw_type, "eval rejected grx/F wrong branch type");
}

void test_hist_suite_rejects_oversized_2d() {
    TempDir td("gr_decode_test_root_eval_h10");
    const auto cp = gr::synth::create_synth_calib_dir(td.path / "calib");
    const auto cfg = gr::load_calib(cp.dir);

    gr::PipelineOptions popts = cfg.pipeline_opts;
    popts.hist.enabled = true;
    // Valid 1D axis alone, but 2D qave_x1_x2 / qave_u1_u2 is (100002^2 * 4) ~= 37.3 GiB.
    popts.hist.vdc_q = gr::HistAxis{0.0, 200.0, 100000};

    gr::RootWriteOptions ropts{};
    ropts.allow_overwrite = true;
    ropts.pipeline_opts = popts;
    const fs::path out_root = td.path / "huge_hist.root";

    bool threw = false;
    try {
        gr::RootOutputWriter writer(out_root, cfg.calib, ropts);
    } catch (const std::invalid_argument& ex) {
        threw = true;
        const std::string msg = ex.what();
        check(msg.find("qave_") != std::string::npos && msg.find("MiB") != std::string::npos,
              "oversized 2D histogram error names histogram and requested size");
    }
    check(threw, "RootOutputWriter rejected oversized 2D histogram before allocation");
    check(!fs::exists(out_root), "no output ROOT file left behind on rejected histogram budget");
}

} // namespace

int main() {
    test_route_independence_schema_and_nan_draw();
    test_eval_rejects_array_and_wrong_type_branches();
    test_hist_suite_rejects_oversized_2d();
    std::cout << "test_root_eval OK\n";
    return 0;
}
