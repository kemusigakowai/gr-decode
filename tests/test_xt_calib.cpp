#include "gr/xt_calib.hpp"
#include "gr/storage.hpp"
#include "synth_nestdaq.hpp"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;

namespace {

void check(bool ok, const std::string& msg) {
    if (!ok) throw std::runtime_error("test_xt_calib failure: " + msg);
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

void test_xt_methods_and_holdout() {
    TempDir td("gr_decode_test_xt");
    const auto cp = gr::synth::create_synth_calib_dir(td.path / "calib");
    const auto cfg = gr::load_calib(cp.dir);

    gr::synth::SynthRunSpec spec{};
    spec.run = 9500;
    spec.events = gr::synth::make_synth_peak_events(150, 0.0, 4.0, 0.0, 0.0, 77, false);
    const fs::path dat = td.path / "run9500.dat";
    const fs::path grd = td.path / "run9500.grd";
    gr::synth::write_file_bytes(dat, gr::synth::build_synth_physics_dat(spec, cfg.calib));
    gr::write_grd_from_nestdaq(dat, grd);

    for (gr::XtMethod method :
         {gr::XtMethod::Integral, gr::XtMethod::SmoothedIntegral, gr::XtMethod::ResidualIterative}) {
        gr::XtGenConfig xcfg{};
        xcfg.method = method;
        xcfg.min_hits_per_plane = 50; // synthetic test size
        xcfg.allow_run_mismatch = true;
        xcfg.eval_pipeline_opts = cfg.pipeline_opts;

        const auto res = gr::generate_and_evaluate_xt_streaming(grd, cfg.calib, xcfg, 64);
        check(res.source_run == 9500, "source_run preserved");
        check(res.candidate_holdout.evaluated_events > 0, "holdout evaluated events > 0");
        for (std::size_t p = 0; p < 4; ++p) {
            check(res.tables[p].time_ns.size() >= 2, "drift table populated");
            check(res.plane_diagnostics[p].in_gate_hits >= 50, "in-gate hits counted");
            for (std::size_t i = 1; i < res.tables[p].time_ns.size(); ++i) {
                check(res.tables[p].time_ns[i] > res.tables[p].time_ns[i - 1],
                      "drift table time_ns strictly increasing");
            }
        }

        const fs::path out_dir = td.path / (std::string("xt_") + gr::xt_method_name(method));
        gr::save_xt_tables(res, out_dir, false);
        for (const char* name : {"x1.dat", "u1.dat", "x2.dat", "u2.dat"}) {
            check(fs::exists(out_dir / name), std::string("saved ") + name);
        }
        // Verify saved tables reload cleanly via apply_xt_dir_to_calib
        const auto reloaded = gr::apply_xt_dir_to_calib(cfg.calib, out_dir);
        check(reloaded.drift_tables[0].time_ns.size() == res.tables[0].time_ns.size(),
              "reloaded x1.dat matches knot count");
    }

    // Verify formatting helper runs cleanly
    gr::XtGenConfig xcfg{};
    xcfg.method = gr::XtMethod::SmoothedIntegral;
    xcfg.min_hits_per_plane = 50;
    xcfg.allow_run_mismatch = true;
    const auto r_dat = gr::generate_and_evaluate_xt_streaming(dat, cfg.calib, xcfg, 64);
    const std::string tbl = gr::format_xt_comparison_table(r_dat);
    check(!tbl.empty(), "format_xt_comparison_table returns non-empty summary");
}

gr::XtCalibrationResult make_valid_dummy_xt() {
    gr::XtCalibrationResult res{};
    for (std::size_t p = 0; p < 4; ++p) {
        res.tables[p].time_ns = {-100.0, 0.0, 100.0};
        res.tables[p].length_cm = {0.0, 0.5, 1.0};
    }
    return res;
}

void test_c1_m1_c2_xt_robustness() {
    TempDir td("gr_decode_test_xt_robust");

    // C2: !geometry.valid rejected in both generate_and_evaluate_xt overloads
    gr::DetectorCalib bad_calib{};
    gr::EventBatch empty{};
    bool threw_mem = false;
    try {
        (void)gr::generate_and_evaluate_xt(empty, empty, bad_calib);
    } catch (const std::invalid_argument&) {
        threw_mem = true;
    }
    check(threw_mem, "C2: generate_and_evaluate_xt rejects !geometry.valid");

    bool threw_stream = false;
    try {
        (void)gr::generate_and_evaluate_xt_streaming(td.path / "nonexistent.grd", bad_calib);
    } catch (const std::invalid_argument&) {
        threw_stream = true;
    }
    check(threw_stream, "C2: generate_and_evaluate_xt_streaming rejects !geometry.valid");

    // M1: mismatched / invalid drift tables rejected before creating out_dir or files
    {
        auto bad = make_valid_dummy_xt();
        bad.tables[2].length_cm.pop_back();
        const fs::path bad_dir = td.path / "should_not_exist";
        bool threw = false;
        try {
            gr::save_xt_tables(bad, bad_dir, true);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        check(threw, "M1: mismatched time_ns/length_cm rejected");
        check(!fs::exists(bad_dir), "M1: rejected save creates no output directory");
    }
    {
        auto bad = make_valid_dummy_xt();
        bad.tables[1].time_ns[1] = bad.tables[1].time_ns[0];
        const fs::path bad_dir = td.path / "should_not_exist_mono";
        bool threw = false;
        try {
            gr::save_xt_tables(bad, bad_dir, true);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        check(threw, "M1: non-increasing time_ns rejected");
        check(!fs::exists(bad_dir), "M1: non-increasing save creates no output directory");
    }
    {
        auto bad = make_valid_dummy_xt();
        bad.tables[3].length_cm[1] = std::numeric_limits<double>::quiet_NaN();
        const fs::path bad_dir = td.path / "should_not_exist_nan";
        bool threw = false;
        try {
            gr::save_xt_tables(bad, bad_dir, true);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        check(threw, "M1: NaN entry rejected");
        check(!fs::exists(bad_dir), "M1: NaN save creates no output directory");
    }

    // C1: protected_paths blocks overwriting direct match and hardlink even with allow_overwrite=true
    const fs::path prot_dir = td.path / "protected";
    fs::create_directories(prot_dir);
    const fs::path orig_x1 = prot_dir / "x1.dat";
    const std::string sentinel = "DO_NOT_OVERWRITE_SENTINEL\n";
    {
        std::ofstream os(orig_x1, std::ios::binary);
        os << sentinel;
    }
    const std::string orig_hash = gr::synth::file_sha256_hex(orig_x1);

    const auto valid_res = make_valid_dummy_xt();
    {
        const fs::path prot_list[1] = {orig_x1};
        bool threw = false;
        try {
            gr::save_xt_tables(valid_res, prot_dir, true, prot_list);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        check(threw, "C1: direct protected path rejected even with allow_overwrite=true");
        check(gr::synth::file_sha256_hex(orig_x1) == orig_hash, "C1: protected file unchanged");
    }
    {
        const fs::path hl_dir = td.path / "hardlink_out";
        fs::create_directories(hl_dir);
        const fs::path hl_target = hl_dir / "u1.dat";
        std::error_code ec;
        fs::create_hard_link(orig_x1, hl_target, ec);
        if (!ec) {
            const fs::path prot_list[1] = {orig_x1};
            bool threw = false;
            try {
                gr::save_xt_tables(valid_res, hl_dir, true, prot_list);
            } catch (const std::runtime_error&) {
                threw = true;
            }
            check(threw, "C1: hardlink equivalent to protected path rejected with allow_overwrite=true");
            check(gr::synth::file_sha256_hex(orig_x1) == orig_hash,
                  "C1: hardlink-protected file unchanged");
        }
    }
    {
        const fs::path sym_dir = td.path / "symlink_out";
        fs::create_directories(sym_dir);
        const fs::path sym_target = sym_dir / "x2.dat";
        std::error_code ec;
        fs::create_symlink(orig_x1, sym_target, ec);
        if (!ec) {
            bool threw = false;
            try {
                gr::save_xt_tables(valid_res, sym_dir, true);
            } catch (const std::runtime_error&) {
                threw = true;
            }
            check(threw, "C1: symlink target file rejected even with allow_overwrite=true");
            check(gr::synth::file_sha256_hex(orig_x1) == orig_hash,
                  "C1: symlink-protected file unchanged");
        }
    }
}

} // namespace

int main() {
    test_xt_methods_and_holdout();
    test_c1_m1_c2_xt_robustness();
    std::cout << "test_xt_calib OK\n";
    return 0;
}
