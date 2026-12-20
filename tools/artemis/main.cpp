#include "exporter.hpp"

#include <Compression.h>
#include <TNamed.h>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;

namespace {

void print_usage(std::ostream& os) {
    os << "usage: gr-decode-artemis <in.dat|in.grd> <out.root> [--calib <dir|conf>] "
          "--profile <file.artprofile> [-f|--force] [--debug] [--jobs 1..8]\n";
}

unsigned parse_jobs(const std::string& s) {
    std::size_t idx = 0;
    const unsigned long val = std::stoul(s, &idx, 10);
    if (idx != s.size() || val < 1 || val > 8) {
        throw std::invalid_argument("invalid --jobs value '" + s + "' (expected 1..8)");
    }
    return static_cast<unsigned>(val);
}

struct CliArgs {
    fs::path input_path;
    fs::path output_path;
    fs::path calib_path;
    fs::path profile_path;
    bool force{false};
    bool debug{false};
    unsigned jobs{1};
};

bool is_option_like_token(const std::string& a) noexcept {
    return a == "-h" || a == "--help" || a == "-f" || a == "--force" ||
           (a.size() >= 2 && a[0] == '-' && a[1] == '-');
}

std::string require_arg_value(int argc, char** argv, int& i, const std::string& flag) {
    if (i + 1 >= argc) {
        throw std::invalid_argument("missing argument for " + flag);
    }
    const std::string next = argv[i + 1];
    if (is_option_like_token(next)) {
        throw std::invalid_argument("missing argument for " + flag + " (got option '" + next + "')");
    }
    ++i;
    return next;
}

CliArgs parse_args(int argc, char** argv) {
    CliArgs args{};
    bool seen_jobs = false;
    int positional = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "-h" || a == "--help") {
            print_usage(std::cout);
            std::exit(0);
        } else if (a == "--calib") {
            args.calib_path = require_arg_value(argc, argv, i, a);
        } else if (a == "--profile") {
            args.profile_path = require_arg_value(argc, argv, i, a);
        } else if (a == "-f" || a == "--force") {
            args.force = true;
        } else if (a == "--debug") {
            args.debug = true;
        } else if (a == "--jobs") {
            if (seen_jobs) throw std::invalid_argument("duplicate option --jobs");
            args.jobs = parse_jobs(require_arg_value(argc, argv, i, a));
            seen_jobs = true;
        } else if (!a.empty() && a[0] == '-') {
            throw std::invalid_argument("unknown option: " + a);
        } else {
            if (positional == 0) args.input_path = a;
            else if (positional == 1) args.output_path = a;
            else throw std::invalid_argument("unexpected positional argument: " + a);
            ++positional;
        }
    }
    if (args.input_path.empty() || args.output_path.empty() || args.profile_path.empty()) {
        throw std::invalid_argument("missing required arguments (<in>, <out>, and --profile)");
    }
    return args;
}

} // namespace

int main(int argc, char** argv) try {
    using namespace gr::artemis;

    const CliArgs args = parse_args(argc, argv);
    gr::set_grd_jobs(args.jobs);

    require(fs::exists(args.input_path), "input file not found: " + args.input_path.string());

    const auto resolved = gr::resolve_calib_path(args.calib_path);
    require(!resolved.path.empty(),
            "calibration not found (pass --calib <dir|conf>, set GR_CALIB, "
            "or run 'gr-decode config set-calib <dir|conf>')");
    if (args.debug) {
        std::cerr << "[INFO] Using calibration (" << gr::calib_source_name(resolved.source)
                  << "): " << resolved.path.string() << '\n';
    }

    Profile profile(args.profile_path.c_str());
    auto cfg = gr::load_calib(resolved.path);
    auto& opts = cfg.pipeline_opts;
    require(opts.enable_mapping && opts.enable_time_calibration && opts.enable_drift_calibration &&
                opts.enable_clustering && opts.enable_tracking,
            "incomplete tracking pipeline in calibration config");
    require((profile.names[Rf].empty() && profile.names[RfRaw].empty()) || cfg.calib.rf_enabled,
            "profile requests RF branch, but calibration disables RF");

    // Pre-check GRD acquisition settings when input is a .grd file; .dat/.grraw are handled seamlessly.
    std::optional<std::uint64_t> expected_grd_events{};
    if (gr::is_grd_file(args.input_path)) {
        const auto meta = gr::inspect_grd_file(args.input_path);
        require(meta.acquisition.known && !meta.acquisition.differs_from(cfg.calib),
                "GRD acquisition settings differ from calibration config");
        expected_grd_events = meta.total_events;
    }

    opts.prune = {};
    opts.prune.prune_raw_hits = !profile.needs_raw();
    opts.enable_spectrum = false;

    gr::AtomicOutputFile staging(args.output_path, args.force, args.input_path);
    staging.close_descriptor_keep_temp();

    Long64_t count = 0;
    {
        Row row(profile);
        FillScratch scratch;
        const int compression =
            ROOT::CompressionSettings(ROOT::RCompressionSetting::EAlgorithm::kZSTD, 1);
        TFile file(staging.temp_path().c_str(), "RECREATE", "", compression);
        require(!file.IsZombie(), "cannot create output ROOT file");
        TTree::SetMaxTreeSize(std::numeric_limits<Long64_t>::max());
        TTree tree(profile.tree.c_str(), "GR Artemis export");
        row.bind(tree, profile, true);

        const bool has_tref = profile.needs_two_sided();
        const auto run = gr::for_each_event(args.input_path, cfg, [&](gr::EventView e) {
            const UInt_t saved_obj_count = has_tref ? TProcessID::GetObjectCount() : 0u;
            fill_event(row, scratch, e, ++count, !profile.header.empty(), opts.track_max_ssr,
                       cfg.calib);
            require(tree.Fill() >= 0, "ROOT Fill failed");
            if (has_tref) TProcessID::SetObjectCount(saved_obj_count);
        });

        require(!run.container.salvaged && run.container.index_complete,
                "refusing incomplete/salvaged input");
        if (expected_grd_events.has_value()) {
            require(static_cast<std::uint64_t>(count) == *expected_grd_events,
                    "decoded event count does not match GRD declared total_events");
            require(!run.container.acquisition.differs_from(cfg.calib),
                    "GRD acquisition settings mismatch");
        }

        require(tree.Write() > 0, "ROOT Write failed");
        std::ostringstream description;
        description << "schema=" << gr::kSchemaVersion
                    << "; slope z=0; wire_base=1; ssr_clamped_to=" << opts.track_max_ssr
                    << "; hbf_order=" << cfg.calib.hbf_order;
        TNamed metadata("gr_decode_artemis", description.str().c_str());
        require(metadata.Write() > 0, "cannot write export metadata");
        tree.SetDirectory(nullptr);
        file.Close();
        require(!file.TestBit(TFile::kWriteError), "ROOT output write error");
    }
    staging.commit();
    std::cout << "entries=" << count << '\n';
    return 0;
} catch (const std::invalid_argument& e) {
    std::cerr << e.what() << '\n';
    print_usage(std::cerr);
    return 2;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
