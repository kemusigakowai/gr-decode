#include "gr/calib.hpp"
#include "synth_nestdaq.hpp"

#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <tuple>

namespace fs = std::filesystem;

namespace {

void check(bool ok, const std::string& msg) {
    if (!ok) throw std::runtime_error("test_calib failure: " + msg);
}

template <class Fn>
void check_throws_invalid(Fn&& fn, const std::string& label) {
    bool caught = false;
    try {
        fn();
    } catch (const std::invalid_argument&) {
        caught = true;
    } catch (const std::runtime_error&) {
        caught = true;
    }
    check(caught, "expected exception for: " + label);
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

void write_text(const fs::path& p, const std::string& s) {
    std::ofstream out(p, std::ios::trunc);
    check(bool(out), "cannot write " + p.string());
    out << s;
}

void test_valid_three_section_calib_and_0based_geometry() {
    TempDir td("gr_decode_test_calib_valid");
    gr::synth::SynthCalibOptions opts{};
    opts.runs = "100-110, 200";
    opts.focal_dispersion_mm_per_pct = -218.51; // negative signed value allowed
    opts.central_momentum_mev_c = 1234.5;
    opts.particle_mass_mev = 938.272;
    opts.bld_vdc_offset_ns = -125.0;
    opts.save_detail = "tracks";
    opts.thx_gate_deg = "-6.5:7.5";
    opts.y_gate_mm = "-25.0:25.0";
    opts.y_proj_z_mm = 120.0;
    opts.kev_per_mm = 41.2;
    const auto paths = gr::synth::create_synth_calib_dir(td.path, opts);

    const auto cfg = gr::load_calib(paths.dir);
    check(!cfg.calib.allow_any_run, "allow_any_run false for explicit runs");
    check(cfg.calib.is_run_applicable(105), "run 105 applicable");
    check(cfg.calib.is_run_applicable(200), "run 200 applicable");
    check(!cfg.calib.is_run_applicable(150), "run 150 not applicable");

    check(std::abs(cfg.calib.kinematics.focal_dispersion_mm_per_pct - (-218.51)) < 1e-12,
          "signed focal_dispersion_mm_per_pct preserved");
    check(std::abs(cfg.calib.kinematics.central_momentum_mev_c - 1234.5) < 1e-12,
          "central_momentum_mev_c loaded");
    check(std::abs(cfg.calib.bld_vdc_offset_ns - (-125.0)) < 1e-12,
          "bld_vdc_offset_ns loaded");
    check(cfg.pipeline_opts.save_detail == gr::SaveDetail::Tracks,
          "save_detail = tracks loaded");
    check(std::abs(cfg.pipeline_opts.thx_min_deg - (-6.5)) < 1e-12 &&
              std::abs(cfg.pipeline_opts.thx_max_deg - 7.5) < 1e-12,
          "thx_gate_deg loaded");
    check(std::abs(cfg.pipeline_opts.y_proj_z_mm - 120.0) < 1e-12,
          "y_proj_z_mm loaded");
    check(std::abs(cfg.pipeline_opts.kev_per_mm - 41.2) < 1e-12,
          "kev_per_mm loaded");

    // Verify 0-based center_wire conversion: yaml center 96.5 -> 95.5, 104.5 -> 103.5
    check(cfg.calib.geometry.valid, "geometry.valid set true when loaded");
    check(std::abs(cfg.calib.geometry.planes[0].center_wire - 95.5) < 1e-12, "x1 center_wire 0-based");
    check(std::abs(cfg.calib.geometry.planes[1].center_wire - 103.5) < 1e-12, "u1 center_wire 0-based");
    check(std::abs(cfg.calib.geometry.planes[2].center_wire - 95.5) < 1e-12, "x2 center_wire 0-based");
    check(std::abs(cfg.calib.geometry.planes[3].center_wire - 103.5) < 1e-12, "u2 center_wire 0-based");

    // Verify drift_table_paths[4] populated
    const std::array<const char*, 4> kPlanes{{"x1.dat", "u1.dat", "x2.dat", "u2.dat"}};
    for (std::size_t p = 0; p < 4; ++p) {
        check(!cfg.calib.drift_table_paths[p].empty() &&
                  cfg.calib.drift_table_paths[p].filename() == kPlanes[p] &&
                  fs::exists(cfg.calib.drift_table_paths[p]),
              std::string("drift_table_paths populated for ") + kPlanes[p]);
    }
    // Verify apply_xt_dir_to_calib updates drift_table_paths[4]
    {
        TempDir td_xt("gr_decode_test_calib_xt_paths");
        for (const char* name : kPlanes) {
            write_text(td_xt.path / name, "2\n-100.0 0.0\n100.0 1.0\n");
        }
        const auto updated = gr::apply_xt_dir_to_calib(cfg.calib, td_xt.path);
        for (std::size_t p = 0; p < 4; ++p) {
            check(fs::equivalent(updated.drift_table_paths[p], td_xt.path / kPlanes[p]),
                  std::string("apply_xt_dir_to_calib updates drift_table_paths for ") + kPlanes[p]);
        }
    }

    // Verify 0-based gr.map wiring
    const auto* x1_w0 = cfg.calib.lookup_channel(0xc0a802a0u, 0);
    const auto* x1_w191 = cfg.calib.lookup_channel(0xc0a802a0u, 191);
    const auto* u1_w207 = cfg.calib.lookup_channel(0xc0a802a1u, 207);
    const auto* ps2_l = cfg.calib.lookup_channel(0xc0a802a9u, 2);
    const auto* rf0 = cfg.calib.lookup_channel(0xc0a802a9u, 10);
    check(x1_w0 && x1_w0->group == static_cast<int>(gr::SignalGroup::VdcChamber) && x1_w0->logical_id == 0,
          "vdc.x1 wire 0 mapped");
    check(x1_w191 && x1_w191->logical_id == 191, "vdc.x1 wire 191 mapped");
    check(u1_w207 && u1_w207->logical_id == 192 + 207, "vdc.u1 wire 207 mapped");
    check(ps2_l && ps2_l->group == static_cast<int>(gr::SignalGroup::PlasticStraight) && ps2_l->logical_id == 2,
          "pla_str.ps2 L mapped");
    check(rf0 && rf0->group == static_cast<int>(gr::SignalGroup::Rf) && rf0->logical_id == 0,
          "rf 0 mapped");

    // Check save_detail = summary and full
    for (const auto& [name, expected] :
         std::vector<std::pair<std::string, gr::SaveDetail>>{
             {"summary", gr::SaveDetail::Summary},
             {"tracks", gr::SaveDetail::Tracks},
             {"full", gr::SaveDetail::Full}}) {
        gr::synth::SynthCalibOptions o2{};
        o2.save_detail = name;
        TempDir td2("gr_decode_test_calib_sd_" + name);
        const auto p2 = gr::synth::create_synth_calib_dir(td2.path, o2);
        const auto c2 = gr::load_calib(p2.conf);
        check(c2.pipeline_opts.save_detail == expected, "save_detail=" + name);
    }
}

void test_vdc_offsets() {
    TempDir td("gr_decode_test_vdc_offsets");
    const auto paths = gr::synth::create_synth_calib_dir(td.path);
    const std::array<int, 4> expected{{0, 192, 400, 592}};
    const auto cfg = gr::load_calib(paths.dir);
    check(cfg.calib.plane_wire_starts == expected, "configured VDC offsets");
    check(gr::DetectorCalib::load_dir(paths.dir).plane_wire_starts == expected, "direct loader");
    int id = 0;
    for (unsigned p = 0; p < 4; ++p) {
        for (int w = 0; w < ((p % 2) ? 208 : 192); ++w) {
            const auto* entry = cfg.calib.lookup_channel(0xc0a802a0u + p, static_cast<std::uint16_t>(w));
            check(entry && entry->logical_id == id, "logical ID " + std::to_string(id));
            ++id;
        }
    }
    const auto overlay = paths.dir / "run.conf";
    write_text(overlay, "[detector]\ncalib_dir = .\nruns = *\n");
    check(gr::load_calib(overlay).calib.plane_wire_starts == expected, "offsets inherited from base");
    fs::remove(paths.conf);
    check_throws_invalid([&] { (void)gr::load_calib(paths.dir); }, "missing calibration file");
    check_throws_invalid([&] { (void)gr::DetectorCalib::load_dir(paths.dir); }, "no direct defaults");
    check_throws_invalid([&] { (void)gr::load_calib(overlay); }, "missing offsets");
    for (const std::string value : {"", "0,192,400", "0,192,400,592,", "0,192,400,592,800",
                                    "0,192,400,592x", "0,,400,592", "-1,192,400,592",
                                    "1,192,400,592", "0,192,192,592", "0,192,401,592",
                                    "0,192,400,591", "0,192,400,800", "0,192,400,9999999999999",
                                    "0,192,400,592\nvdc_id_offsets = 0,192,400,592"}) {
        write_text(overlay, "[detector]\ncalib_dir = .\nvdc_id_offsets = " + value + "\n");
        check_throws_invalid([&] { (void)gr::load_calib(overlay); }, "bad offsets: " + value);
    }
    write_text(overlay, "[detector]\ncalib_dir = .\nvdc_id_offsets = 0,192,400,592\n");
    check(gr::load_calib(overlay).calib.plane_wire_starts == expected, "standalone offsets");
}

void test_retired_keys_and_invalid_values() {
    TempDir td("gr_decode_test_calib_retired");
    const auto paths = gr::synth::create_synth_calib_dir(td.path);

    const std::vector<std::pair<std::string, std::string>> bad_confs = {
        {"a_gate", "[detector]\ncalib_dir = .\n[analysis]\na_gate = -0.1:0.1\n"},
        {"focal_a", "[detector]\ncalib_dir = .\n[hist]\nfocal_a = -0.1:0.1/100\n"},
        {"focal_b", "[detector]\ncalib_dir = .\n[hist]\nfocal_b = -0.1:0.1/100\n"},
        {"dispersion_mm_per_percent",
         "[detector]\ncalib_dir = .\n[analysis]\ndispersion_mm_per_percent = 154.51\n"},
        {"legacy_artemis_mode",
         "[detector]\ncalib_dir = .\n[analysis]\nlegacy_artemis_mode = true\n"},
        {"zero_dispersion",
         "[detector]\ncalib_dir = .\n[analysis]\nfocal_dispersion_mm_per_pct = 0.0\n"},
        {"bad_save_detail",
         "[detector]\ncalib_dir = .\n[analysis]\nsave_detail = hits\n"},
        {"artemis_section",
         "[detector]\ncalib_dir = .\n[artemis]\nkev_per_mm = 34.6\n"},
    };

    for (const auto& [label, body] : bad_confs) {
        const fs::path bad = td.path / (label + ".conf");
        write_text(bad, body);
        check_throws_invalid([&] { (void)gr::load_calib(bad); }, label);
    }

    (void)paths;
}

void test_gr_map_duplicate_rejected() {
    TempDir td("gr_decode_test_calib_dup_map");
    gr::synth::create_synth_calib_dir(td.path);
    write_text(td.path / "dup_log.map",
               "vdc.x1 0 0x02a0 0\n"
               "vdc.x1 0 0x02a0 1\n");
    write_text(td.path / "dup_log.conf",
               "[detector]\ncalib_dir = .\nmap = dup_log.map\n");
    check_throws_invalid([&] { (void)gr::load_calib(td.path / "dup_log.conf"); },
                         "duplicate logical element in gr.map");

    write_text(td.path / "dup_phys.map",
               "vdc.x1 0 0x02a0 0\n"
               "vdc.x1 1 0x02a0 0\n");
    write_text(td.path / "dup_phys.conf",
               "[detector]\ncalib_dir = .\nmap = dup_phys.map\n");
    check_throws_invalid([&] { (void)gr::load_calib(td.path / "dup_phys.conf"); },
                         "duplicate electronics channel in gr.map");
}

void test_resolve_calib_path_priority() {
    TempDir td("gr_decode_test_calib_resolve");
    const auto p_cli = td.path / "cli.conf";
    const auto p_env = td.path / "env.conf";
    const auto p_cwd_dir = td.path / "cwd";
    const auto p_cfg_dir = td.path / "xdg";
    fs::create_directories(p_cwd_dir);
    fs::create_directories(p_cfg_dir / "gr-decode");
    write_text(p_cli, "");
    write_text(p_env, "");
    write_text(p_cwd_dir / "calib.conf", "");
    write_text(p_cfg_dir / "gr-decode" / "calib", (td.path / "user.conf").string() + "\n");

    const fs::path orig_cwd = fs::current_path();
    const char* orig_env = std::getenv("GR_CALIB");
    const char* orig_xdg = std::getenv("XDG_CONFIG_HOME");
    const std::string saved_env = orig_env ? orig_env : "";
    const std::string saved_xdg = orig_xdg ? orig_xdg : "";
    const bool had_env = (orig_env != nullptr);
    const bool had_xdg = (orig_xdg != nullptr);

    try {
        fs::current_path(p_cwd_dir);
        setenv("XDG_CONFIG_HOME", p_cfg_dir.c_str(), 1);
        setenv("GR_CALIB", p_env.c_str(), 1);

        // 1. CLI wins
        const auto r1 = gr::resolve_calib_path(p_cli);
        check(r1.source == gr::CalibSource::Cli && r1.path == p_cli, "CLI priority");

        // 2. GR_CALIB wins over ./calib.conf & user config
        const auto r2 = gr::resolve_calib_path({});
        check(r2.source == gr::CalibSource::Env && r2.path == p_env, "GR_CALIB priority");

        // 3. ./calib.conf wins over user config
        unsetenv("GR_CALIB");
        const auto r3 = gr::resolve_calib_path({});
        check(r3.source == gr::CalibSource::Cwd && r3.path == "calib.conf", "cwd calib.conf priority");

        // 4. User config fallback
        fs::current_path(td.path);
        const auto r4 = gr::resolve_calib_path({});
        check(r4.source == gr::CalibSource::UserConfig && r4.path == td.path / "user.conf",
              "user config fallback");
    } catch (...) {
        fs::current_path(orig_cwd);
        if (had_env) setenv("GR_CALIB", saved_env.c_str(), 1);
        else unsetenv("GR_CALIB");
        if (had_xdg) setenv("XDG_CONFIG_HOME", saved_xdg.c_str(), 1);
        else unsetenv("XDG_CONFIG_HOME");
        throw;
    }

    fs::current_path(orig_cwd);
    if (had_env) setenv("GR_CALIB", saved_env.c_str(), 1);
    else unsetenv("GR_CALIB");
    if (had_xdg) setenv("XDG_CONFIG_HOME", saved_xdg.c_str(), 1);
    else unsetenv("XDG_CONFIG_HOME");
}

void test_geometry_presence_and_validation_c2_h9_l2() {
    // C2: only one YAML present must fail; both missing leaves geometry.valid == false
    {
        TempDir td("gr_decode_test_calib_c2_geom_only");
        const auto paths = gr::synth::create_synth_calib_dir(td.path);
        fs::remove(paths.dir / "plane.yaml");
        check_throws_invalid([&] { (void)gr::load_calib(paths.dir); }, "only geometry.yaml present");
    }
    {
        TempDir td("gr_decode_test_calib_c2_plane_only");
        const auto paths = gr::synth::create_synth_calib_dir(td.path);
        fs::remove(paths.dir / "geometry.yaml");
        check_throws_invalid([&] { (void)gr::load_calib(paths.dir); }, "only plane.yaml present");
    }
    {
        TempDir td("gr_decode_test_calib_c2_both_missing");
        const auto paths = gr::synth::create_synth_calib_dir(td.path);
        fs::remove(paths.dir / "geometry.yaml");
        fs::remove(paths.dir / "plane.yaml");
        const auto cfg = gr::load_calib(paths.dir);
        check(!cfg.calib.geometry.valid, "both YAMLs missing leaves geometry.valid == false");
    }

    // H9: E593-compatible plane_config key accepted
    const std::string valid_geom = "position: [0.0, 0.0, 0.0]\nangle: 0.0\nturned: 0\nplane_config: prm/gr/plane.yaml\n";
    const std::string valid_plane =
        "- x1:\n    z: -180.0\n    nWire: 192\n    cellSize: 6.0\n    angle: 0.0\n    center: 96.5\n"
        "- u1:\n    z: -140.0\n    nWire: 208\n    cellSize: 6.0\n    angle: 48.2\n    center: 104.5\n"
        "- x2:\n    z: 140.0\n    nWire: 192\n    cellSize: 6.0\n    angle: 0.0\n    center: 96.5\n"
        "- u2:\n    z: 180.0\n    nWire: 208\n    cellSize: 6.0\n    angle: 48.2\n    center: 104.5\n";
    {
        TempDir td("gr_decode_test_calib_h9_ok");
        write_text(td.path / "geometry.yaml", valid_geom);
        write_text(td.path / "plane.yaml", valid_plane);
        const auto geom = gr::build_gr_geometry_from_yaml(td.path / "geometry.yaml", td.path / "plane.yaml");
        check(geom.valid, "E593-compatible plane_config accepted and geometry.valid == true");
    }

    // H9: malformed geometry.yaml / plane.yaml cases rejected
    const std::vector<std::tuple<std::string, std::string, std::string>> bad_yamls = {
        {"missing_center",
         "position: [0.0, 0.0, 0.0]\nangle: 0.0\nturned: 0\n",
         "- x1:\n    z: -180.0\n    nWire: 192\n    cellSize: 6.0\n    angle: 0.0\n"
         "- u1:\n    z: -140.0\n    nWire: 208\n    cellSize: 6.0\n    angle: 48.2\n    center: 104.5\n"
         "- x2:\n    z: 140.0\n    nWire: 192\n    cellSize: 6.0\n    angle: 0.0\n    center: 96.5\n"
         "- u2:\n    z: 180.0\n    nWire: 208\n    cellSize: 6.0\n    angle: 48.2\n    center: 104.5\n"},
        {"zero_cell_size",
         "position: [0.0, 0.0, 0.0]\nangle: 0.0\nturned: 0\n",
         "- x1:\n    z: -180.0\n    nWire: 192\n    cellSize: 0.0\n    angle: 0.0\n    center: 96.5\n"
         "- u1:\n    z: -140.0\n    nWire: 208\n    cellSize: 6.0\n    angle: 48.2\n    center: 104.5\n"
         "- x2:\n    z: 140.0\n    nWire: 192\n    cellSize: 6.0\n    angle: 0.0\n    center: 96.5\n"
         "- u2:\n    z: 180.0\n    nWire: 208\n    cellSize: 6.0\n    angle: 48.2\n    center: 104.5\n"},
        {"nan_center",
         "position: [0.0, 0.0, 0.0]\nangle: 0.0\nturned: 0\n",
         "- x1:\n    z: -180.0\n    nWire: 192\n    cellSize: 6.0\n    angle: 0.0\n    center: nan\n"
         "- u1:\n    z: -140.0\n    nWire: 208\n    cellSize: 6.0\n    angle: 48.2\n    center: 104.5\n"
         "- x2:\n    z: 140.0\n    nWire: 192\n    cellSize: 6.0\n    angle: 0.0\n    center: 96.5\n"
         "- u2:\n    z: 180.0\n    nWire: 208\n    cellSize: 6.0\n    angle: 48.2\n    center: 104.5\n"},
        {"trailing_text_on_number",
         "position: [0.0, 0.0, 0.0]\nangle: 0.0\nturned: 0\n",
         "- x1:\n    z: -180.0\n    nWire: 192\n    cellSize: 6.0\n    angle: 0.0\n    center: 96.5mm\n"
         "- u1:\n    z: -140.0\n    nWire: 208\n    cellSize: 6.0\n    angle: 48.2\n    center: 104.5\n"
         "- x2:\n    z: 140.0\n    nWire: 192\n    cellSize: 6.0\n    angle: 0.0\n    center: 96.5\n"
         "- u2:\n    z: 180.0\n    nWire: 208\n    cellSize: 6.0\n    angle: 48.2\n    center: 104.5\n"},
        {"trailing_junk_on_position",
         "position: [0.0, 0.0, 0.0] extra\nangle: 0.0\nturned: 0\n",
         valid_plane},
        {"duplicate_plane",
         "position: [0.0, 0.0, 0.0]\nangle: 0.0\nturned: 0\n",
         valid_plane +
             "- x1:\n    z: -180.0\n    nWire: 192\n    cellSize: 6.0\n    angle: 0.0\n    center: 96.5\n"},
        {"unknown_geom_key",
         "position: [0.0, 0.0, 0.0]\nangle: 0.0\nturned: 0\nbogus: 123\n",
         valid_plane},
        {"unknown_plane_key",
         "position: [0.0, 0.0, 0.0]\nangle: 0.0\nturned: 0\n",
         "- x1:\n    z: -180.0\n    nWire: 192\n    cellSize: 6.0\n    angle: 0.0\n    center: 96.5\n    extra: 1\n"
         "- u1:\n    z: -140.0\n    nWire: 208\n    cellSize: 6.0\n    angle: 48.2\n    center: 104.5\n"
         "- x2:\n    z: 140.0\n    nWire: 192\n    cellSize: 6.0\n    angle: 0.0\n    center: 96.5\n"
         "- u2:\n    z: 180.0\n    nWire: 208\n    cellSize: 6.0\n    angle: 48.2\n    center: 104.5\n"},
        {"invalid_turned",
         "position: [0.0, 0.0, 0.0]\nangle: 0.0\nturned: 2\n",
         valid_plane},
        {"huge_nwire",
         "position: [0.0, 0.0, 0.0]\nangle: 0.0\nturned: 0\n",
         "- x1:\n    z: -180.0\n    nWire: 513\n    cellSize: 6.0\n    angle: 0.0\n    center: 96.5\n"
         "- u1:\n    z: -140.0\n    nWire: 208\n    cellSize: 6.0\n    angle: 48.2\n    center: 104.5\n"
         "- x2:\n    z: 140.0\n    nWire: 192\n    cellSize: 6.0\n    angle: 0.0\n    center: 96.5\n"
         "- u2:\n    z: 180.0\n    nWire: 208\n    cellSize: 6.0\n    angle: 48.2\n    center: 104.5\n"},
    };
    for (const auto& [label, gy, py] : bad_yamls) {
        TempDir td("gr_decode_test_calib_h9_" + label);
        write_text(td.path / "geometry.yaml", gy);
        write_text(td.path / "plane.yaml", py);
        check_throws_invalid([&] {
            (void)gr::build_gr_geometry_from_yaml(td.path / "geometry.yaml", td.path / "plane.yaml");
        }, "H9 " + label);
    }

    // L2: huge declared drift table count fails cleanly without OOM
    {
        TempDir td("gr_decode_test_calib_l2");
        const auto paths = gr::synth::create_synth_calib_dir(td.path);
        write_text(paths.dir / "x1.dat", "2000000000\n0.0 0.0\n");
        bool got_runtime_error = false;
        try {
            (void)gr::load_calib(paths.dir);
        } catch (const std::bad_alloc&) {
            check(false, "L2 huge declared drift table count caused std::bad_alloc");
        } catch (const std::runtime_error&) {
            got_runtime_error = true;
        }
        check(got_runtime_error, "L2 huge declared drift table count throws runtime_error cleanly");
    }
}

} // namespace

int main() {
    test_valid_three_section_calib_and_0based_geometry();
    test_vdc_offsets();
    test_retired_keys_and_invalid_values();
    test_gr_map_duplicate_rejected();
    test_resolve_calib_path_priority();
    test_geometry_presence_and_validation_c2_h9_l2();
    std::cout << "test_calib OK\n";
    return 0;
}
