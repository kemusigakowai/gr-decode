#include "gr/gr.hpp"

#ifdef GR_ARTEMIS_ONLINE_DATA
#include <cerrno>
#include <system_error>
#include <unistd.h>
#endif

#ifdef GR_HAS_ONLINE
#include <atomic>
#include <chrono>
#include <csignal>
#include <thread>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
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

namespace {

struct CliUsageError : public std::invalid_argument {
    using std::invalid_argument::invalid_argument;
};

#ifdef GR_HAS_ONLINE
std::atomic<bool> g_sigint{false};
void on_sigint(int) { g_sigint.store(true); }
#endif

bool is_help_flag(const std::string& a) noexcept {
    return a == "-h" || a == "--help";
}

bool is_force_flag(const std::string& a) noexcept {
    return a == "-f" || a == "--force";
}

bool ends_with(const std::string& s, const std::string& suffix) noexcept {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool is_option_like_token(const std::string& a) noexcept {
    if (is_help_flag(a) || is_force_flag(a)) return true;
    return a.size() >= 2 && a[0] == '-' && a[1] == '-';
}

std::string require_arg_value(const std::vector<std::string>& args,
                              std::size_t& i,
                              const std::string& flag) {
    if (i + 1 >= args.size()) {
        throw CliUsageError("missing value after " + flag);
    }
    const std::string& next = args[i + 1];
    if (is_option_like_token(next)) {
        throw CliUsageError("missing value after " + flag + " (got option '" + next + "')");
    }
    return args[++i];
}

unsigned parse_jobs_cli(const std::string& flag, const std::string& s, bool& seen_jobs) {
    if (seen_jobs) {
        throw CliUsageError("duplicate option " + flag);
    }
    if (s.size() != 1 || s[0] < '1' || s[0] > '8') {
        throw CliUsageError(flag + " expects an integer in 1..8");
    }
    seen_jobs = true;
    return static_cast<unsigned>(s[0] - '0');
}

std::string trim_ws(std::string s) {
    auto not_space = [](unsigned char c) { return !std::isspace(c); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
    s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
    return s;
}

double parse_double_cli(const std::string& flag, const std::string& s) {
    std::size_t idx = 0;
    double v = 0.0;
    try {
        v = std::stod(s, &idx);
    } catch (...) {
        throw CliUsageError("invalid numeric value '" + s + "' for " + flag);
    }
    if (idx != s.size() || !std::isfinite(v)) {
        throw CliUsageError("invalid numeric value '" + s + "' for " + flag);
    }
    return v;
}

std::uint32_t parse_u32_cli(const std::string& flag, const std::string& s) {
    if (s.empty() || s[0] == '-') {
        throw CliUsageError("invalid unsigned integer '" + s + "' for " + flag);
    }
    std::size_t idx = 0;
    unsigned long v = 0;
    try {
        v = std::stoul(s, &idx, 0);
    } catch (...) {
        throw CliUsageError("invalid unsigned integer '" + s + "' for " + flag);
    }
    if (idx != s.size() || v > 0xfffffffful) {
        throw CliUsageError("invalid unsigned integer '" + s + "' for " + flag);
    }
    return static_cast<std::uint32_t>(v);
}

std::pair<double, double> parse_range_cli(const std::string& flag, const std::string& s) {
    const auto colon = s.find(':');
    if (colon == std::string::npos || s.find(':', colon + 1) != std::string::npos) {
        throw CliUsageError("expected <min>:<max> for " + flag + ", got '" + s + "'");
    }
    const double lo = parse_double_cli(flag, trim_ws(s.substr(0, colon)));
    const double hi = parse_double_cli(flag, trim_ws(s.substr(colon + 1)));
    if (!(lo < hi)) {
        throw CliUsageError(flag + " requires min < max, got '" + s + "'");
    }
    return {lo, hi};
}

std::pair<double, double> parse_pair_cli(const std::string& flag, const std::string& s) {
    const auto comma = s.find(',');
    if (comma == std::string::npos || s.find(',', comma + 1) != std::string::npos) {
        throw CliUsageError("expected <c1>,<c2> for " + flag + ", got '" + s + "'");
    }
    const double v1 = parse_double_cli(flag, trim_ws(s.substr(0, comma)));
    const double v2 = parse_double_cli(flag, trim_ws(s.substr(comma + 1)));
    return {v1, v2};
}

std::string missing_calib_hint(const std::string& context) {
    return context +
           " requires calibration (pass --calib <dir|conf>, set GR_CALIB, "
           "place ./calib.conf, or run 'gr-decode config set-calib <dir|conf>')";
}

std::string format_human_bytes(std::uint64_t bytes) {
    std::ostringstream os;
    os << std::fixed << std::setprecision(2);
    if (bytes >= 1024ull * 1024ull * 1024ull) {
        os << (static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0)) << " GiB";
    } else if (bytes >= 1024ull * 1024ull) {
        os << (static_cast<double>(bytes) / (1024.0 * 1024.0)) << " MiB";
    } else if (bytes >= 1024ull) {
        os << (static_cast<double>(bytes) / 1024.0) << " KiB";
    } else {
        os << bytes << " B";
        return os.str();
    }
    os << " (" << bytes << " B)";
    return os.str();
}

std::string format_compact_bytes(std::uint64_t bytes) {
    std::ostringstream os;
    os << std::fixed << std::setprecision(1);
    if (bytes >= 1024ull * 1024ull * 1024ull) {
        os << (static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0)) << " GiB";
    } else if (bytes >= 1024ull * 1024ull) {
        os << (static_cast<double>(bytes) / (1024.0 * 1024.0)) << " MiB";
    } else if (bytes >= 1024ull) {
        os << (static_cast<double>(bytes) / 1024.0) << " KiB";
    } else {
        os << bytes << " B";
    }
    return os.str();
}

enum class InputFormatKind {
    NestDaqDat,   // Raw NestDAQ FileSink / TimeFrame (.dat)
    NestDaqGrraw, // Online raw capture (.grraw)
    Grd,          // GR Event Data container (.grd, GRD1)
    Root,         // Unified CERN ROOT (.root)
};

InputFormatKind detect_input_format(const fs::path& p) {
    const std::string ext = p.extension().string();
    if (ext == ".grz") {
        throw CliUsageError("'.grz' format has been retired; use '.grd' (GR Event Data) instead");
    }
    if (ext == ".froot" || ext == ".aroot" || ext == ".wroot") {
        throw CliUsageError("'" + ext + "' has been retired in v2.0; use unified '.root' instead");
    }
    if (ext == ".bld") {
        throw CliUsageError("'.bld' (Tamii BLD1+MT) is output-only in gr-decode v2.0 and cannot be used as an input file");
    }

    std::ifstream in(p, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open input file: " + p.string());
    std::array<std::uint8_t, 8> hdr{};
    in.read(reinterpret_cast<char*>(hdr.data()), 8);
    const auto got = static_cast<std::size_t>(in.gcount());

    if (got >= 4 && hdr[0] == 'B' && hdr[1] == 'L' && hdr[2] == 'D' && hdr[3] == '1') {
        throw CliUsageError("'.bld' (Tamii BLD1+MT) is output-only in gr-decode v2.0 and cannot be used as an input file");
    }
    if (got >= 4 && hdr[0] == 'r' && hdr[1] == 'o' && hdr[2] == 'o' && hdr[3] == 't') {
        return InputFormatKind::Root;
    }
    if (got == 8 && gr::read_le<std::uint64_t>(hdr, 0) == gr::magic64_le("GRD1\x0d\x0a\x1a\x0a")) {
        return InputFormatKind::Grd;
    }
    if (got == 8 && gr::read_le<std::uint64_t>(hdr, 0) == gr::magic64_le("GRZ1\x0d\x0a\x1a\x0a")) {
        throw CliUsageError("'.grz' format has been retired; use '.grd' (GR Event Data) instead");
    }
    if (got == 8 && gr::read_le<std::uint64_t>(hdr, 0) == gr::magic64_le("GRRAW001")) {
        return InputFormatKind::NestDaqGrraw;
    }

    if (ext == ".root") return InputFormatKind::Root;
    if (ext == ".grd") return InputFormatKind::Grd;
    if (ext == ".grraw") return InputFormatKind::NestDaqGrraw;
    return InputFormatKind::NestDaqDat;
}

[[maybe_unused]] bool is_raw_nestdaq_format(InputFormatKind k) noexcept {
    return k == InputFormatKind::NestDaqDat || k == InputFormatKind::NestDaqGrraw;
}

enum class TargetFormatKind {
    Grd,  // .grd  (ROOT-independent GR Event Data rev3)
    Bld,  // .bld  (output-only Tamii BLD1+MT Ver 4.0)
    Root, // .root (unified gr-decode ROOT format, schema 2.0)
};

TargetFormatKind resolve_target_format(const fs::path& out_path) {
    const std::string name = out_path.filename().string();
    if (ends_with(name, ".aroot") || ends_with(name, ".wroot") || ends_with(name, ".froot")) {
        throw CliUsageError(
            "output extension '" + out_path.extension().string() +
            "' has been retired in v2.0; use unified '.root' instead");
    }
    if (ends_with(name, ".grd")) return TargetFormatKind::Grd;
    if (ends_with(name, ".bld")) return TargetFormatKind::Bld;
    if (ends_with(name, ".root")) return TargetFormatKind::Root;
    throw CliUsageError(
        "unsupported output format '" + name + "' (expected extension: .grd, .bld, or .root)");
}

void warn_on_acquisition(const gr::AcquisitionMetadata& a, const gr::DetectorCalib& c) {
    if (a.differs_from(c)) {
        std::cerr << "[WARN] Input trigger/window differs from current calibration. Stored slices are unchanged.\n";
    }
    if (a.gaps || a.sampled || a.selected_hbf) {
        std::cerr << "[WARN] Limited acquisition coverage: " << a.json() << '\n';
    }
}

void warn_on_run_mismatch(const gr::DetectorCalib& calib, std::uint64_t run, bool user_calib_active) {
    if (!user_calib_active || run == 0) return;
    if (!calib.is_run_applicable(run)) {
        std::cerr << "[WARN] Run number mismatch: input run " << run
                  << " is outside calibration '" << calib.calib_id
                  << "' runs [" << calib.applicable_runs_string()
                  << "]; continuing.\n";
    }
}

void warn_on_trigger_diagnostics(const gr::TriggerAssociationSummary& sum, std::uint64_t events) {
    const std::uint64_t mm = sum.status_count(gr::TriggerMatchStatus::MissingMeta);
    if (mm > 0) {
        std::cerr << "[WARN] " << mm
                  << " SLICE frame(s) lacked a preceding META trigger record (missing_meta).\n";
    }
    if (sum.full_timeframes > 0 && events == 0) {
        std::cerr << "[WARN] Input has " << sum.full_timeframes
                  << " FULL TimeFrame(s) (" << sum.raw_leading_words
                  << " leading TDC hits) without software triggers -> 0 events emitted.";
        if (!sum.observed_fems.empty()) {
            const auto& first_fem = *sum.observed_fems.begin();
            char hbuf[16];
            std::snprintf(hbuf, sizeof(hbuf), "0x%08x", first_fem.first);
            std::cerr << " Set 'full_trigger = " << hbuf << ":"
                      << (first_fem.second.first_leading_channel ? *first_fem.second.first_leading_channel : 0)
                      << "' under [detector] in calib.conf.";
        }
        std::cerr << '\n';
    }
}

void print_debug_trigger_and_fems(const gr::TriggerAssociationSummary& sum) {
    std::cerr << "[DEBUG] frames: meta=" << sum.meta_frames
              << " slice=" << sum.slice_frames
              << " full=" << sum.full_timeframes
              << " raw_leading=" << sum.raw_leading_words
              << " raw_trailing=" << sum.raw_trailing_words << '\n';
    std::cerr << "[DEBUG] HBF: reversed=" << sum.reversed_hbf << " missing=" << sum.missing_hbf
              << " duplicate=" << sum.duplicate_hbf << " late=" << sum.late_hbf << '\n';
    if (sum.has_any_status_counts()) {
        std::cerr << "[DEBUG] trigger_status:";
        for (std::size_t i = 0; i < gr::kTriggerStatusCount; ++i) {
            if (sum.status_counts[i] > 0) {
                std::cerr << ' '
                          << gr::trigger_status_name(static_cast<gr::TriggerMatchStatus>(i))
                          << '=' << sum.status_counts[i];
            }
        }
        std::cerr << '\n';
    }
    if (!sum.trigger_window_flag_counts.empty()) {
        std::cerr << "[DEBUG] trigger_window_flags:";
        for (const auto& [fl, cnt] : sum.trigger_window_flag_counts) {
            std::cerr << " 0x" << std::hex << static_cast<unsigned>(fl) << std::dec << '=' << cnt;
        }
        std::cerr << '\n';
    }
    if (!sum.observed_fems.empty()) {
        std::cerr << "[DEBUG] observed_fems (" << sum.observed_fems.size() << "):";
        for (const auto& [fid, info] : sum.observed_fems) {
            char hbuf[16];
            std::snprintf(hbuf, sizeof(hbuf), "0x%08x", fid);
            std::cerr << ' ' << hbuf << "(L=" << info.leading_hits << ",T=" << info.trailing_hits;
            if (info.first_leading_channel) std::cerr << ",ch0=" << *info.first_leading_channel;
            std::cerr << ')';
        }
        std::cerr << '\n';
    }
}

#ifdef GR_HAS_ROOT_SINK
void warn_on_drift_range(const gr::ReconStats& st) {
    if (st.gated_plane_hits < 100) return;
    const double pct = 100.0 * static_cast<double>(st.out_of_range_drift_hits) /
                       static_cast<double>(st.gated_plane_hits);
    if (pct > 1.0) {
        std::ostringstream os;
        os << std::fixed << std::setprecision(1)
           << "[WARN] High out-of-range drift hits (" << st.out_of_range_drift_hits
           << '/' << st.gated_plane_hits << " = " << pct
           << "%): check X-t calibration table\n";
        std::cerr << os.str();
    }
}

void print_debug_provenance(const gr::RunProvenance& prov, gr::SaveDetail detail) {
    const auto& st = prov.stats;
    std::cerr << "[DEBUG] calib=" << prov.calib_id
              << " save_detail=" << gr::save_detail_name(detail)
              << " run=" << prov.run
              << " start_unixtime=" << prov.start_unixtime << '\n'
              << "[DEBUG] stats: events=" << st.input_events
              << " raw_hits=" << st.total_raw_hits
              << " signals=" << st.mapped_signals
              << " plane_hits=" << st.gated_plane_hits
              << " clusters=" << st.total_clusters
              << " tracks=" << st.reconstructed_tracks
              << " good_fit=" << st.good_fit_events << '\n'
              << "[DEBUG] detail: unique_ref=" << st.unique_reference_events
              << " no_ref=" << st.no_reference_events
              << " multi_ref=" << st.multi_reference_events
              << " out_of_xt=" << st.out_of_range_drift_hits
              << " rej_non_unique_planes=" << st.rejected_non_unique_plane_tracks
              << " rej_ambiguous_seed=" << st.rejected_ambiguous_seed_tracks
              << " focal_spectrum_entries=" << st.focal_spectrum_entries << '\n';
}
#endif

void print_top_help(std::ostream& os) {
    os <<
R"(gr-decode - Grand Raiden / NestDAQ Data Conversion & Reconstruction CLI

Usage:
  gr-decode inspect <file...> [--full-scan] [--debug] [--jobs 1..8]
  gr-decode convert <in> <out> [--calib <dir|conf>] [--xt <dir>] [--hbf <id>] [--all-tracks] [--full] [--salvage] [-f|--force] [--debug] [--jobs 1..8]
  gr-decode xt <in...> <out_dir> [--calib <dir|conf>] [--method smoothed|integral|iterative] [-f|--force] [--debug] [--jobs 1..8]
  gr-decode eval <in> [--calib <dir|conf>] [--thx <min:max>] [--y <min:max>] [--x <min:max>] [--corr <c1,c2> | --auto-corr] [--holdout] [--kev-per-mm <val>] [--plot <file.pdf|png|svg>] [--log <file.tsv>] [-f|--force] [--debug] [--jobs 1..8]
  gr-decode online [--artemis [<zmq_endpoint>]] [--calib <dir|conf>] [--workdir <dir>] [--port <5955>] [--output <new.hist.root>]
  gr-decode online --replay <input.dat> --output <new.hist.root> [--calib <dir|conf>] [--workdir <dir>]
  gr-decode online <zmq_endpoint> [--calib <dir|conf> | --no-calib] [--save <out.grraw>] [--port <8080>] [--pull] [--sampled] [-f|--force] [--debug]
  gr-decode config [set-calib <dir|conf> | unset-calib]
  gr-decode --help | --version

Commands:
  inspect   Header/index inspection for one or more files (.dat / .grraw / .grd / .root)
  convert   Convert between supported formats (.dat/.grraw/.grd -> .grd, .bld, or .root)
  xt        Generate and evaluate VDC X-t drift tables from one or more .grd or .dat runs
  eval      Evaluate focal-plane resolution (focal_x) and angular aberration (.root / .grd / .dat / .grraw)
  online    Connect to a NestDAQ ZeroMQ stream (default: SUB) for live HTTP DQM dashboard and optional .grraw capture
  config    View, set, or unset the default calibration path (used when --calib is omitted)

Exit codes:
  0   Normal completion
  1   Processing failure (corrupted input, I/O error, refused overwrite/alias, failed fit)
  2   Command-line usage or configuration error
  3   Incomplete input detected (inspect) or explicit partial recovery saved (convert --salvage)

Run 'gr-decode <command> --help' for command-specific options.
)";
}

void print_inspect_help(std::ostream& os) {
    os <<
R"(Usage:
  gr-decode inspect <file...> [--full-scan] [--debug] [--jobs 1..8]

Read-only file inspection across .dat, .grraw, .grd, and unified .root.
(.bld is output-only and is not accepted as an input file.)
When given multiple files, displays a compact aligned summary table (one row per file).
By default, reads only headers, footer indices, or a <=1 MiB head sample.
Exits with code 3 when any inspected file is incomplete, truncated, or salvaged.

Options:
  --full-scan   Stream through entire file(s) in batches for exact frame, event, hit, and CRC32 verification
  --jobs <1..8> Number of worker threads for GRD1 decompression
  --debug       Print detailed diagnostics (observed FEMs, trigger statistics, metadata) to stderr
  -h, --help    Show this help message and exit
)";
}

void print_convert_help(std::ostream& os) {
    os <<
R"(Usage:
  gr-decode convert <in> <out> [--calib <dir|conf>] [--xt <dir>] [--hbf <id>] [--all-tracks] [--full] [--salvage] [-f|--force] [--debug] [--jobs 1..8]

Convert between supported formats (target inferred from <out> extension: .grd, .bld, or .root):
  .dat / .grraw -> .grd   Strip transport/empty-META headers into ROOT-independent GR Event Data (no --calib needed)
  .grd / .dat   -> .bld   Export AMANEQ hits to output-only Tamii BLD1+MT Ver 4.0 (calibration required)
  .grd / .dat   -> .root  Reconstruct unified gr-decode ROOT (schema 2.0: tree + focal_x + hist/ + gr_meta; calibration required)

When --calib is omitted, calibration is resolved in order: GR_CALIB -> ./calib.conf -> user default ('gr-decode config').
For .root output, default detail is 'summary' (fixed-length scalars and small fixed arrays only).
Effective detail level is max(calib.conf save_detail, CLI flag): --all-tracks raises to 'tracks', --full raises to 'full'.
Normal conversions validate input completeness strictly (exiting 1 with no output on truncation/CRC error).

Options:
  --calib <dir|conf>   Calibration directory with calib.conf or a config file ([detector] vdc_id_offsets required)
  --xt <dir>           Override VDC X-t drift tables from an X-t table directory
  --hbf <id>           Extract a single Heartbeat Frame <id> into <out.grd>
  --all-tracks         Include variable-length all-track arrays in .root output
  --full               Include tracks plus board state, hits, clusters, raw hits, and signals in .root output
  --salvage            Salvage contiguous verified prefix chunks from a tail-truncated .grd -> .root (exits 3)
  --jobs <1..8>        Number of worker threads for GRD1 compression/decompression
  -f, --force          Overwrite existing output file (same-file, hardlink, and symlink aliases are always refused)
  --debug              Print reconstruction statistics, trigger diagnostics, and conversion details to stderr
  -h, --help           Show this help message and exit
)";
}

void print_xt_help(std::ostream& os) {
    os <<
R"(Usage:
  gr-decode xt <in...> <out_dir> [--calib <dir|conf>] [--method smoothed|integral|iterative] [-f|--force] [--debug] [--jobs 1..8]

Generate 4-plane VDC X-t drift tables (x1.dat, u1.dat, x2.dat, u2.dat) with 80/20 holdout evaluation
across one or more input .grd / .dat / .grraw runs in batches.
Silent on normal success (emits [WARN] on quality degradation); pass --debug for the holdout table.
When --calib is omitted, calibration is resolved via GR_CALIB -> ./calib.conf -> user default ('gr-decode config').

Options:
  --calib <dir|conf>                     Baseline calibration directory or calib.conf file
  --method <smoothed|integral|iterative> X-t table estimator (default: smoothed)
  --jobs <1..8>                          Number of worker threads for GRD1 decompression
  -f, --force                            Overwrite existing <out_dir>
  --debug                                Print baseline vs candidate holdout comparison table to stderr
  -h, --help                             Show this help message and exit
)";
}

void print_eval_help(std::ostream& os) {
    os <<
R"(Usage:
  gr-decode eval <in> [--calib <dir|conf>] [--thx <min:max>] [--y <min:max>] [--x <min:max>] [--corr <c1,c2> | --auto-corr] [--holdout] [--kev-per-mm <val>] [--plot <file.pdf|png|svg>] [--log <file.tsv>] [-f|--force] [--debug] [--jobs 1..8]

Evaluate focal-plane position & energy resolution (focal_x) and 1st/2nd-order horizontal
angular aberration (X_corr = grx + c1*grthx + c2*grthx^2, angles in degrees [deg]) from
unified .root, or directly from .grd / .dat / .grraw (streaming in memory without temporary ROOT files)
using a binned Gaussian fit on peak +/- 10 mm (Poisson, then chi2). Failed fits return 1.
For .root inputs, gates and kev_per_mm inherit from gr_meta unless overridden by --calib or flags.
For .grd / .dat / .grraw inputs, calibration is resolved via --calib -> GR_CALIB -> ./calib.conf -> user default.

Options:
  --calib <dir|conf>          Calibration directory or calib.conf file
  --thx <min:max>             Horizontal angle gate [deg]
  --y <min:max>               Vertical projection gate Y + Z*tan(grthy) [mm] (Z from calib.conf y_proj_z_mm / gr_meta)
  --x <min:max>               Peak search window [mm] (default: -600:600 or focal_x_mm axis)
  --corr <c1,c2>              1st/2nd-order aberration coefficients [mm/deg, mm/deg^2] (exclusive with --auto-corr)
  --holdout                   Evaluate every fifth event only. With --auto-corr train on the remaining 80%.
  --auto-corr                 Auto-fit optimal (c1, c2) around the peak in --x window by iterative least squares
  --kev-per-mm <val>          Focal-plane dispersion scale [keV/mm]
  --plot <file.pdf|png|svg>   Save 2-panel diagnostic plot (left: thx vs X_corr 2D, right: gated focal_x + fit)
  --log <file.tsv>            Append pure TSV resolution row (auto-writes header on new/empty file)
  --jobs <1..8>               Number of worker threads for GRD1 decompression
  -f, --force                 Overwrite existing --plot output file
  --debug                     Print resolved calibration source to stderr
  -h, --help                  Show this help message and exit
)";
}

void print_online_help(std::ostream& os) {
    os <<
R"(Usage:
  gr-decode online [--artemis [<zmq_endpoint>]] [--calib <dir|conf>] [--workdir <dir>] [--port <5955>] [--output <new.hist.root>]
  gr-decode online --replay <input.dat> --output <new.hist.root> [--calib <dir|conf>] [--workdir <dir>]
  gr-decode online <zmq_endpoint> [--calib <dir|conf> | --no-calib] [--save <out.grraw>] [--port <8080>] [--pull] [--sampled] [-f|--force] [--debug]

E593 JSROOT (Linux build with Artemis, arthist and ROOT RHTTP):
  No endpoint: discover GR_FS/dqm/0 via Redis (E593_REDIS_HOST, E593_REDIS_PORT).
  --artemis <zmq_endpoint> or --endpoint <zmq_endpoint> skips Redis.
  --workdir <dir>      Artemis user directory containing hist/gr (default: ART_WORKDIR)
  --port <port>        Localhost THttpServer port (default: 5955)
  --output <file>      Save histograms on exit without overwriting an existing file
  --replay <input.dat> Project a file without Redis or HTTP (requires --output)

Standard DQM (positional endpoint without --artemis):
Connects via ZMQ SUB (PUB/SUB, matching NestDAQ DQM channels) by default; pass --pull for PUSH/PULL streams.
When --calib is omitted, automatically applies resolved default calibration if configured (pass --no-calib to disable).
Prints the bound localhost HTTP URL on startup; press Ctrl+C to stop cleanly.

Options:
  --calib <dir|conf>   Calibration directory or calib.conf file for live VDC efficiency, thx [deg] vs X, & focal_x DQM
  --no-calib           Disable automatic calibration lookup (run raw FEM occupancy / capture only)
  --save <out.grraw>   Save lossless online raw capture (.grraw) alongside live DQM
  --port <port>        Localhost HTTP dashboard port (default: 8080; 0 = ephemeral)
  --sampled            Mark a sampled monitoring stream in DQM and saved captures
  --pull               Connect via ZMQ PULL instead of default SUB (for PUSH/PULL test/replay streams)
  -f, --force          Overwrite existing --save <out.grraw> file
  --debug              Print startup endpoints, calibration source, and shutdown receive statistics to stderr
  -h, --help           Show this help message and exit
)";
}

void print_config_help(std::ostream& os) {
    os <<
R"(Usage:
  gr-decode config
  gr-decode config set-calib <dir|conf>
  gr-decode config unset-calib

View or manage the default calibration path used when --calib is omitted.

Resolution order (highest priority first):
  1. CLI option:          --calib <dir|conf>
  2. Environment var:     GR_CALIB
  3. Current directory:   ./calib.conf
  4. User default file:   $XDG_CONFIG_HOME/gr-decode/calib (or ~/.config/gr-decode/calib)

Subcommands:
  (none)                  Show active calibration path, resolution source, and saved user default
  set-calib <dir|conf>    Validate and save normalized absolute path as user default
  unset-calib             Remove saved user default calibration path
  -h, --help              Show this help message and exit
)";
}

struct InspectOutcome {
    int rc{0};
    std::string detail_block;
    std::string file_col;
    std::string format_col;
    std::string run_col;
    std::string summary_col;
    std::string size_col;
    std::string status_col;
};

InspectOutcome inspect_one_file(const fs::path& input, bool full_scan, bool debug) {
    const InputFormatKind fmt = detect_input_format(input);
    InspectOutcome out{};
    out.file_col = input.string();
    std::ostringstream blk;

    // 1. Unified CERN ROOT (.root)
    if (fmt == InputFormatKind::Root) {
#ifdef GR_HAS_ROOT_SINK
        const auto sum = gr::inspect_root_file(input);
        std::vector<std::string> contents;
        if (sum.has_tree) contents.emplace_back("tree(" + std::to_string(sum.entries) + ")");
        if (sum.has_focal_x_hist) contents.emplace_back("focal_x");
        if (sum.has_hist_dir) contents.emplace_back("hist/");
        if (sum.has_gr_meta) contents.emplace_back("gr_meta");

        std::ostringstream clist;
        if (contents.empty()) clist << "(no GR trees)";
        for (std::size_t i = 0; i < contents.size(); ++i) {
            if (i) clist << ", ";
            clist << contents[i];
        }

        blk << "Format:   GR Unified ROOT (.root"
            << (sum.schema_version.empty() ? "" : ", schema " + sum.schema_version) << ")\n"
            << "Run:      " << (sum.run != 0 ? std::to_string(sum.run) : std::string("unknown")) << '\n'
            << "Events:   " << sum.entries << '\n'
            << "Contents: " << clist.str() << '\n';
        if (!sum.save_detail.empty()) {
            blk << "Detail:   " << sum.save_detail
                << (sum.has_kinematics_branch ? " (with kinematics)" : "") << '\n';
        }
        blk << "Size:     " << format_human_bytes(sum.bytes) << '\n';

        int exit_rc = 0;
        if (sum.input_incomplete || sum.input_salvaged) {
            blk << "Status:   INCOMPLETE (salvaged partial input"
                << (sum.salvage_reason.empty() ? "" : ": " + sum.salvage_reason) << ")\n";
            exit_rc = 3;
        }

        if (debug) {
            std::cerr << "[DEBUG] root (" << input.string()
                      << "): tracks=" << (sum.has_tracks_branch ? "yes" : "no")
                      << " raw_hits=" << (sum.has_raw_hits_branch ? "yes" : "no")
                      << " signals=" << (sum.has_signals_branch ? "yes" : "no")
                      << " plane_hits=" << (sum.has_plane_hits_branch ? "yes" : "no")
                      << " clusters=" << (sum.has_clusters_branch ? "yes" : "no")
                      << " kinematics=" << (sum.has_kinematics_branch ? "yes" : "no") << '\n';
            if (!sum.meta_json.empty()) {
                std::cerr << "[DEBUG] gr_meta: " << sum.meta_json << '\n';
            }
        }
        out.rc = exit_rc;
        out.detail_block = blk.str();
        out.format_col = "ROOT (.root)";
        out.run_col = (sum.run != 0) ? std::to_string(sum.run) : "unknown";
        out.summary_col = std::to_string(sum.entries) + " events";
        out.size_col = format_compact_bytes(sum.bytes);
        out.status_col = (exit_rc == 0) ? "OK" : "INCOMPLETE";
        return out;
#else
        throw std::runtime_error("inspecting ROOT files requires building gr-decode with -DGR_ENABLE_ROOT=ON");
#endif
    }

    // 2. GR Event Data (.grd, AMANEQ-only rev3)
    if (fmt == InputFormatKind::Grd) {
        gr::GrdMetadata meta{};
        std::uint64_t display_events = 0;
        std::uint64_t display_items = 0;
        std::optional<std::uint32_t> obs_min_hbf, obs_max_hbf;

        if (!full_scan) {
            meta = gr::inspect_grd_file(input, true);
            display_events = meta.total_events;
            display_items = meta.total_items;
            if (meta.has_hbf_range || meta.min_hbf_id != 0 || meta.max_hbf_id != 0) {
                obs_min_hbf = meta.min_hbf_id;
                obs_max_hbf = meta.max_hbf_id;
            }
        } else {
            meta = gr::verify_grd_file(input);
            display_events = meta.recovered_events;
            display_items = meta.recovered_items;
            if (meta.has_hbf_range) {
                obs_min_hbf = meta.min_hbf_id;
                obs_max_hbf = meta.max_hbf_id;
            }
        }

        blk << "Format:    GR Event Data (.grd, rev" << meta.format_version << " AMANEQ)\n"
            << "Run:       " << meta.run << '\n';
        if (debug) std::cerr << "[DEBUG] acquisition=" << meta.acquisition.json() << '\n';
        if (meta.index_complete) {
            blk << "Events:    " << display_events << " (" << display_items << " hits, "
                << meta.chunks.size() << (full_scan ? " chunks verified" : " chunks") << ")\n";
        } else {
            blk << "Events:    " << meta.recovered_events << " recoverable";
            if (meta.declared_counts_known) {
                blk << " of " << meta.declared_events << " declared";
            } else {
                blk << " (declared total unknown)";
            }
            blk << " (" << meta.recovered_items << " recoverable hits";
            if (meta.declared_counts_known) {
                blk << " of " << meta.declared_items << " declared";
            }
            blk << ", " << meta.verified_chunks << " chunks verified)\n";
        }
        blk << "HBF Range: ";
        if (obs_min_hbf && obs_max_hbf) {
            blk << *obs_min_hbf << " .. " << *obs_max_hbf;
            if (!meta.index_complete && meta.declared_counts_known &&
                (meta.declared_min_hbf_id != 0 || meta.declared_max_hbf_id != 0) &&
                (meta.declared_min_hbf_id != *obs_min_hbf || meta.declared_max_hbf_id != *obs_max_hbf)) {
                blk << " (declared " << meta.declared_min_hbf_id << " .. " << meta.declared_max_hbf_id << ')';
            }
            blk << '\n';
        } else {
            blk << "none\n";
        }
        blk << "Size:      " << format_human_bytes(meta.file_bytes) << '\n';
        if (!meta.index_complete) {
            blk << "Status:    INCOMPLETE (" << gr::grd_integrity_status_name(meta.integrity)
                << ": " << meta.salvage_reason;
            if (meta.first_unreadable_offset.has_value()) {
                blk << ", offset=" << *meta.first_unreadable_offset;
            }
            blk << ")\n";
        }
        if (debug) {
            std::cerr << "[DEBUG] grd (" << input.string() << "): version=" << meta.format_version
                      << " index_complete=" << (meta.index_complete ? "true" : "false")
                      << " integrity=" << gr::grd_integrity_status_name(meta.integrity)
                      << " verified_chunks=" << meta.verified_chunks
                      << " start_unixtime=" << meta.start_unixtime
                      << " comment=\"" << meta.run_comment << "\"\n"
                      << "[DEBUG] exposure: total_meta=" << meta.total_meta_frames
                      << " dropped_empty_meta=" << meta.dropped_empty_meta_frames
                      << " slice_frames=" << meta.slice_frames
                      << " full_timeframes=" << meta.full_timeframes
                      << " hbf_frames=" << meta.total_hbf_frames
                      << " throttle_words=" << meta.total_throttling_words << '\n';
            if (full_scan) {
                print_debug_trigger_and_fems(meta.trigger_summary);
            }
        }
        out.rc = meta.index_complete ? 0 : 3;
        out.detail_block = blk.str();
        out.format_col = "GRD (.grd)";
        out.run_col = std::to_string(meta.run);
        out.summary_col = meta.index_complete
                              ? (std::to_string(display_events) + " events")
                              : (std::to_string(meta.recovered_events) + " recoverable");
        out.size_col = format_compact_bytes(meta.file_bytes);
        out.status_col = meta.index_complete ? "OK" : "INCOMPLETE";
        return out;
    }

    // 3. Raw NestDAQ (.dat / .grraw) O(1) head sample (when !full_scan)
    if (!full_scan) {
        const std::uint64_t total_bytes = fs::file_size(input);
        gr::EventBuilderOptions eb_opts{};
        eb_opts.warn_hbf = false;
        eb_opts.reader.envelope = gr::EnvelopePolicy::RawFramesNoEnvelope;
        eb_opts.reader.allow_unknown_sized_records = true;

        if (fmt == InputFormatKind::NestDaqDat) {
            std::ifstream probe(input, std::ios::binary);
            std::array<std::uint8_t, 8> m{};
            probe.read(reinterpret_cast<char*>(m.data()), 8);
            if (probe.gcount() == 8 &&
                (gr::read_le<std::uint64_t>(m, 0) == gr::magic64_le("FILESNK") ||
                 (gr::read_le<std::uint64_t>(m, 0) & 0xffffffffffffull) == 0x4b4e53454c49ull)) {
                eb_opts.reader.envelope = gr::EnvelopePolicy::RequireCompleteFile;
            }
        }

        gr::TopLevelStreamReader reader(eb_opts.reader);
        gr::EventBuilder eb(eb_opts);
        gr::EventBatch sample_batch;
        std::uint64_t records_seen = 0;
        std::uint64_t sampled_events = 0;
        std::optional<std::uint32_t> first_hbf;
        std::uint64_t tap_run = 0;
        bool head_incomplete = false;
        std::string head_incomplete_reason;

        auto on_rec = [&](const gr::RecordView& r) {
            ++records_seen;
            eb.accept_record(r, sample_batch);
            for (std::size_t i = 0; i < sample_batch.num_events(); ++i) {
                if (!first_hbf && sample_batch.has_heartbeat[i]) {
                    first_hbf = sample_batch.hbf_id[i];
                }
            }
            if (sample_batch.num_events() >= 256) {
                sampled_events += sample_batch.num_events();
                sample_batch.clear_keep_capacity();
            }
        };

        constexpr std::size_t kMaxSampleBytes = 1024 * 1024;
        try {
            if (fmt == InputFormatKind::NestDaqGrraw) {
                std::ifstream in(input, std::ios::binary);
                std::array<std::uint8_t, 16> fhdr{};
                in.read(reinterpret_cast<char*>(fhdr.data()), 16);
                if (in.bad()) throw std::runtime_error("I/O error reading .grraw header");
                if (!in) {
                    head_incomplete = true;
                    head_incomplete_reason = "truncated .grraw file header";
                } else {
                    std::size_t bytes_sampled = 16;
                    std::size_t msgs = 0;
                    bool stopped_early = false;
                    while (in.peek() != EOF) {
                        if (bytes_sampled >= kMaxSampleBytes || msgs >= 64) {
                            stopped_early = true;
                            break;
                        }
                        std::array<std::uint8_t, 32> mhdr{};
                        in.read(reinterpret_cast<char*>(mhdr.data()), 32);
                        if (in.bad()) throw std::runtime_error("I/O error reading .grraw message header");
                        if (!in) {
                            head_incomplete = true;
                            head_incomplete_reason = "truncated .grraw message header";
                            break;
                        }
                        bytes_sampled += 32;
                        const std::uint64_t mrun = gr::read_le<std::uint64_t>(mhdr, 16);
                        const std::uint32_t nparts = gr::read_le<std::uint32_t>(mhdr, 28);
                        if (mrun != 0 && mrun != 0xffffffffffffffffull && tap_run == 0) tap_run = mrun;
                        bool ok = true;
                        for (std::uint32_t p = 0; p < nparts; ++p) {
                            std::array<std::uint8_t, 4> pl{};
                            in.read(reinterpret_cast<char*>(pl.data()), 4);
                            if (in.bad()) throw std::runtime_error("I/O error reading .grraw part length");
                            if (!in) { ok = false; break; }
                            const std::uint32_t plen = gr::read_le<std::uint32_t>(pl, 0);
                            if (plen > 64u * 1024u * 1024u) throw std::runtime_error(".grraw part exceeds cap");
                            std::vector<std::uint8_t> part(plen);
                            in.read(reinterpret_cast<char*>(part.data()), static_cast<std::streamsize>(plen));
                            if (in.bad()) throw std::runtime_error("I/O error reading .grraw part payload");
                            if (!in) { ok = false; break; }
                            bytes_sampled += 4 + plen;
                            reader.feed(part, on_rec);
                        }
                        if (!ok) {
                            head_incomplete = true;
                            head_incomplete_reason = "truncated .grraw part payload";
                            break;
                        }
                        ++msgs;
                    }
                    if (!stopped_early && !head_incomplete) {
                        reader.finish();
                    }
                }
            } else {
                std::ifstream in(input, std::ios::binary);
                std::vector<std::uint8_t> chunk(65536);
                std::size_t bytes_sampled = 0;
                bool stopped_early = false;
                while (in) {
                    if (bytes_sampled >= kMaxSampleBytes ||
                        (records_seen >= 64 &&
                         (eb.summary().slice_frames >= 1 || eb.summary().full_timeframes >= 1))) {
                        stopped_early = true;
                        break;
                    }
                    const std::size_t to_read = std::min<std::size_t>(chunk.size(), kMaxSampleBytes - bytes_sampled);
                    in.read(reinterpret_cast<char*>(chunk.data()), static_cast<std::streamsize>(to_read));
                    if (in.bad()) throw std::runtime_error("I/O error reading " + input.string());
                    const auto got = static_cast<std::size_t>(in.gcount());
                    if (got == 0) break;
                    bytes_sampled += got;
                    reader.feed(gr::ByteSpan(chunk.data(), got), on_rec);
                }
                if (!stopped_early && in.eof()) {
                    reader.finish();
                }
            }
        } catch (const gr::FormatException& fex) {
            const auto code = fex.diagnostic().code;
            if (code == gr::ErrorCode::IoError) throw;
            if (records_seen == 0 && code == gr::ErrorCode::UnknownMagic) throw;
            head_incomplete = true;
            head_incomplete_reason = fex.what();
        }

        eb.finish(sample_batch);
        sampled_events += sample_batch.num_events();
        for (std::size_t i = 0; i < sample_batch.num_events(); ++i) {
            if (!first_hbf && sample_batch.has_heartbeat[i]) {
                first_hbf = sample_batch.hbf_id[i];
            }
        }

        const auto& sum = eb.summary();
        const std::uint64_t run = (eb.current_run() != 0) ? eb.current_run() : tap_run;
        std::string layout = "EMPTY";
        if (sum.meta_frames > 0 && sum.slice_frames > 0) layout = "META+SLICE";
        else if (sum.full_timeframes > 0) layout = "FULL";
        else if (sum.slice_frames > 0) layout = "SLICE";
        else if (sum.meta_frames > 0) layout = "META";

        blk << "Format: "
            << (fmt == InputFormatKind::NestDaqGrraw ? "NestDAQ online raw capture (.grraw)"
                                                     : "NestDAQ FileSink (.dat)")
            << '\n'
            << "Run:    " << run << '\n'
            << "Size:   " << format_human_bytes(total_bytes) << '\n'
            << "Layout: " << layout << " (" << sum.observed_fems.size() << " FEMs sampled";
        if (first_hbf) blk << ", first HBF " << *first_hbf;
        blk << ")\n";
        if (head_incomplete) {
            blk << "Status: INCOMPLETE (" << head_incomplete_reason
                << "; recoverable_events_in_sample=" << sampled_events << ")\n";
        }
        if (debug) {
            print_debug_trigger_and_fems(sum);
        }
        out.rc = head_incomplete ? 3 : 0;
        out.detail_block = blk.str();
        out.format_col = (fmt == InputFormatKind::NestDaqGrraw) ? "NestDAQ (.grraw)" : "NestDAQ (.dat)";
        out.run_col = std::to_string(run);
        out.summary_col = layout + " (" + std::to_string(sum.observed_fems.size()) + " FEMs)";
        out.size_col = format_compact_bytes(total_bytes);
        out.status_col = head_incomplete ? "INCOMPLETE" : "OK";
        return out;
    }

    // 4. Raw NestDAQ (.dat / .grraw) --full-scan in strict O(1) RAM
    const std::uint64_t disk_bytes = fs::file_size(input);
    gr::EventBuilder eb{};
    gr::EventBatch batch;
    std::uint64_t total_events = 0;
    std::uint64_t total_raw_hits = 0;
    std::optional<std::uint32_t> min_hbf, max_hbf;

    auto drain_batch = [&]() {
        for (std::size_t i = 0; i < batch.num_events(); ++i) {
            if (batch.has_heartbeat[i]) {
                min_hbf = min_hbf ? std::min(*min_hbf, batch.hbf_id[i]) : batch.hbf_id[i];
                max_hbf = max_hbf ? std::max(*max_hbf, batch.hbf_id[i]) : batch.hbf_id[i];
            }
        }
        total_events += batch.num_events();
        total_raw_hits += batch.raw_hits.size();
        batch.clear_keep_capacity();
    };

    const auto cmeta = gr::stream_records_auto(
        input,
        [&](const gr::RecordView& r) {
            eb.accept_record(r, batch);
            if (batch.num_events() >= 1024) {
                drain_batch();
            }
        },
        gr::ReaderOptions{},
        true);
    eb.finish(batch);
    drain_batch();

    const auto& sum = eb.summary();
    const std::uint64_t run = (eb.current_run() != 0) ? eb.current_run() : cmeta.run;
    const char* fmt_label =
        (fmt == InputFormatKind::NestDaqGrraw) ? "NestDAQ online raw capture (.grraw)"
                                               : "NestDAQ FileSink (.dat)";

    blk << "Format:   " << fmt_label << '\n'
        << "Run:      " << run << '\n'
        << "Size:     " << format_human_bytes(disk_bytes) << '\n'
        << "Frames:   META=" << sum.meta_frames
        << ", SLICE=" << sum.slice_frames
        << ", FULL=" << sum.full_timeframes;
    if (min_hbf && max_hbf) blk << " (HBF " << *min_hbf << " .. " << *max_hbf << ')';
    blk << '\n'
        << "Events:   " << total_events
        << (cmeta.index_complete ? " (" : " recoverable (")
        << total_raw_hits << " raw hits, "
        << sum.observed_fems.size() << " FEMs)\n";
    if (!cmeta.index_complete) {
        blk << "Status:   INCOMPLETE (" << gr::grd_integrity_status_name(cmeta.integrity)
            << ": " << cmeta.salvage_reason;
        if (cmeta.truncation_warning_offset.has_value()) {
            blk << ", offset=" << *cmeta.truncation_warning_offset;
        }
        blk << ")\n";
    }
    if (debug) {
        print_debug_trigger_and_fems(sum);
    }
    out.rc = cmeta.index_complete ? 0 : 3;
    out.detail_block = blk.str();
    out.format_col = (fmt == InputFormatKind::NestDaqGrraw) ? "NestDAQ (.grraw)" : "NestDAQ (.dat)";
    out.run_col = std::to_string(run);
    out.summary_col = std::to_string(total_events) + (cmeta.index_complete ? " events" : " recoverable");
    out.size_col = format_compact_bytes(disk_bytes);
    out.status_col = cmeta.index_complete ? "OK" : "INCOMPLETE";
    return out;
}

int cmd_inspect(const std::vector<std::string>& args) {
    for (const auto& a : args) {
        if (is_help_flag(a)) {
            print_inspect_help(std::cout);
            return 0;
        }
    }

    bool full_scan = false;
    bool debug = false;
    bool seen_jobs = false;
    unsigned jobs = 1;
    std::vector<fs::path> pos;

    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto& a = args[i];
        if (a == "--full-scan") full_scan = true;
        else if (a == "--debug") debug = true;
        else if (a == "--jobs") jobs = parse_jobs_cli(a, require_arg_value(args, i, a), seen_jobs);
        else if (!a.empty() && a[0] == '-') {
            throw CliUsageError("unknown option: " + a);
        } else {
            pos.emplace_back(a);
        }
    }
    if (pos.empty()) {
        throw CliUsageError("expected at least one <file>");
    }
    if (seen_jobs) gr::set_grd_jobs(jobs);

    if (pos.size() == 1) {
        const InspectOutcome single = inspect_one_file(pos[0], full_scan, debug);
        std::cout << single.detail_block;
        return single.rc;
    }

    std::vector<InspectOutcome> rows;
    rows.reserve(pos.size());
    int max_rc = 0;
    std::size_t w_file = 4, w_fmt = 6, w_run = 3, w_sum = 7, w_sz = 4;
    for (const auto& p : pos) {
        InspectOutcome r = inspect_one_file(p, full_scan, debug);
        if (r.rc > max_rc) max_rc = r.rc;
        w_file = std::max(w_file, r.file_col.size());
        w_fmt = std::max(w_fmt, r.format_col.size());
        w_run = std::max(w_run, r.run_col.size());
        w_sum = std::max(w_sum, r.summary_col.size());
        w_sz = std::max(w_sz, r.size_col.size());
        rows.push_back(std::move(r));
    }

    std::cout << std::left
              << std::setw(static_cast<int>(w_file)) << "FILE" << "  "
              << std::setw(static_cast<int>(w_fmt)) << "FORMAT" << "  "
              << std::right << std::setw(static_cast<int>(w_run)) << "RUN" << "  "
              << std::left << std::setw(static_cast<int>(w_sum)) << "SUMMARY" << "  "
              << std::right << std::setw(static_cast<int>(w_sz)) << "SIZE" << "  "
              << std::left << "STATUS\n";
    for (const auto& r : rows) {
        std::cout << std::left
                  << std::setw(static_cast<int>(w_file)) << r.file_col << "  "
                  << std::setw(static_cast<int>(w_fmt)) << r.format_col << "  "
                  << std::right << std::setw(static_cast<int>(w_run)) << r.run_col << "  "
                  << std::left << std::setw(static_cast<int>(w_sum)) << r.summary_col << "  "
                  << std::right << std::setw(static_cast<int>(w_sz)) << r.size_col << "  "
                  << std::left << r.status_col << '\n';
    }
    return max_rc;
}

int cmd_convert(const std::vector<std::string>& args) {
    for (const auto& a : args) {
        if (is_help_flag(a)) {
            print_convert_help(std::cout);
            return 0;
        }
    }

    fs::path calib_path, xt_path;
    std::optional<std::uint32_t> hbf_id;
    bool all_tracks = false;
    bool full_detail = false;
    bool salvage = false;
    bool force = false;
    bool debug = false;
    bool seen_jobs = false;
    unsigned jobs = 1;
    std::vector<fs::path> pos;

    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto& a = args[i];
        if (a == "--calib") calib_path = require_arg_value(args, i, a);
        else if (a == "--xt") xt_path = require_arg_value(args, i, a);
        else if (a == "--hbf") hbf_id = parse_u32_cli(a, require_arg_value(args, i, a));
        else if (a == "--jobs") jobs = parse_jobs_cli(a, require_arg_value(args, i, a), seen_jobs);
        else if (a == "--all-tracks") all_tracks = true;
        else if (a == "--full") full_detail = true;
        else if (a == "--salvage") salvage = true;
        else if (a == "--wsana-fit") {
            throw CliUsageError("--wsana-fit has been removed in v2.0; output is unified '.root'");
        } else if (is_force_flag(a)) force = true;
        else if (a == "--debug") debug = true;
        else if (!a.empty() && a[0] == '-') {
            throw CliUsageError("unknown option: " + a);
        } else {
            pos.emplace_back(a);
        }
    }
    if (pos.size() != 2) {
        throw CliUsageError("expected <in> <out>");
    }
    if (seen_jobs) gr::set_grd_jobs(jobs);

    const fs::path& in_path = pos[0];
    const fs::path& out_path = pos[1];
    const InputFormatKind in_fmt = detect_input_format(in_path);
    if (in_fmt == InputFormatKind::Root) {
        throw CliUsageError(
            "ROOT files (.root) are terminal analysis outputs and cannot be used as 'convert' inputs");
    }
    const TargetFormatKind out_fmt = resolve_target_format(out_path);

    if ((all_tracks || full_detail) && out_fmt != TargetFormatKind::Root) {
        throw CliUsageError("--all-tracks and --full are only applicable to .root output");
    }
    if (salvage) {
        if (hbf_id.has_value()) {
            throw CliUsageError("--salvage cannot be combined with --hbf");
        }
        if (in_fmt != InputFormatKind::Grd || out_fmt != TargetFormatKind::Root) {
            throw CliUsageError("--salvage is only supported for .grd -> .root conversions");
        }
    }

    gr::verify_output_path_safety(out_path, in_path, force);

    const bool calib_required =
        (out_fmt == TargetFormatKind::Root || out_fmt == TargetFormatKind::Bld);
    const gr::ResolvedCalibPath resolved_calib = gr::resolve_calib_path(calib_path);

    std::optional<gr::CalibConfig> user_calib;
    if (resolved_calib.source != gr::CalibSource::None) {
        if (resolved_calib.source == gr::CalibSource::Cli || calib_required) {
            user_calib = gr::load_calib(resolved_calib.path);
            user_calib->pipeline_opts.allow_run_mismatch = true;
            if (debug) {
                std::cerr << "[DEBUG] calib_source=" << gr::calib_source_name(resolved_calib.source)
                          << " calib_path=" << resolved_calib.path.string() << '\n';
            }
            if (!xt_path.empty()) {
                user_calib->calib = gr::apply_xt_dir_to_calib(user_calib->calib, xt_path);
            }
        } else {
            try {
                user_calib = gr::load_calib(resolved_calib.path);
                user_calib->pipeline_opts.allow_run_mismatch = true;
                if (debug) {
                    std::cerr << "[DEBUG] calib_source=" << gr::calib_source_name(resolved_calib.source)
                              << " calib_path=" << resolved_calib.path.string() << '\n';
                }
            } catch (const std::exception& ex) {
                std::cerr << "[WARN] Ignoring unreadable default calibration '"
                          << resolved_calib.path.string() << "' ("
                          << gr::calib_source_name(resolved_calib.source)
                          << "): " << ex.what() << '\n';
            }
        }
    } else if (!xt_path.empty()) {
        throw CliUsageError(missing_calib_hint("--xt <dir>"));
    }

    // 1. Target == .grd (calibration-free AMANEQ rev3 event container / HBF slice extraction)
    if (out_fmt == TargetFormatKind::Grd) {
        if (!xt_path.empty()) {
            throw CliUsageError("--xt <dir> is only applicable when converting to .root");
        }
        if (in_fmt == InputFormatKind::Grd) {
            if (!hbf_id) {
                throw CliUsageError("input is already a .grd file (pass --hbf <id> to extract a single HBF slice)");
            }
            const auto gmeta = gr::extract_grd_by_hbf(in_path, out_path, *hbf_id, force);
            if (debug) {
                std::cerr << "[DEBUG] convert --hbf " << *hbf_id << ": run=" << gmeta.run
                          << " events=" << gmeta.total_events
                          << " hits=" << gmeta.total_items
                          << " chunks=" << gmeta.chunks.size()
                          << " out_bytes=" << gmeta.file_bytes << '\n';
            }
            return 0;
        }

        gr::GrdWriteOptions gw_opts{};
        gw_opts.allow_overwrite = force;
        gw_opts.filter_hbf_id = hbf_id;

        gr::EventBuilderOptions eb_opts{};
        if (user_calib) {
            eb_opts.before_ticks_4ns = user_calib->calib.slicer_before_ticks;
            eb_opts.after_ticks_4ns = user_calib->calib.slicer_after_ticks;
            eb_opts.full_hw_trigger = user_calib->calib.full_hw_trigger;
            eb_opts.full_hbf = user_calib->calib.full_hbf;
            eb_opts.hbf_order = user_calib->calib.hbf_order;
        }
        const auto gmeta = gr::write_grd_from_nestdaq(in_path, out_path, eb_opts, gw_opts);
        if (user_calib) {
            warn_on_run_mismatch(user_calib->calib, gmeta.run, true);
        }
        if (!hbf_id) {
            warn_on_trigger_diagnostics(gmeta.trigger_summary, gmeta.total_events);
        }
        if (debug) {
            print_debug_trigger_and_fems(gmeta.trigger_summary);
            std::cerr << "[DEBUG] convert -> .grd: run=" << gmeta.run
                      << " start_unixtime=" << gmeta.start_unixtime
                      << " events=" << gmeta.total_events
                      << " raw_hits=" << gmeta.total_items
                      << " dropped_empty_meta=" << gmeta.dropped_empty_meta_frames
                      << " chunks=" << gmeta.chunks.size()
                      << " out_bytes=" << gmeta.file_bytes << '\n';
        }
        return 0;
    }

    if (hbf_id) {
        throw CliUsageError("--hbf <id> slice extraction requires a .grd output file");
    }

    // 2. Target == .bld (output-only Tamii BLD1+MT Ver 4.0)
    if (out_fmt == TargetFormatKind::Bld) {
        if (!user_calib) {
            throw CliUsageError(missing_calib_hint("converting AMANEQ data (.dat/.grraw/.grd) to .bld"));
        }

        const gr::DetectorCalib& active_calib = user_calib->calib;
        gr::PipelineOptions bld_popts = user_calib->pipeline_opts;
        bld_popts.allow_run_mismatch = true;
        bld_popts.enable_drift_calibration = false;
        bld_popts.enable_clustering = false;
        bld_popts.enable_tracking = false;
        bld_popts.enable_spectrum = false;
        bld_popts.prune = gr::OutputPruneOptions{};

        const auto eb_opts = gr::slicing_options(active_calib);

        gr::BldExportOptions bld_opts{};
        bld_opts.allow_overwrite = force;
        bld_opts.source_input_path = in_path;
        gr::Bld1StreamWriter bld_writer(out_path, active_calib, bld_opts);

        constexpr std::size_t kBatchSize = 2048;
        const auto sres = gr::run_streaming_pipeline(
            in_path, active_calib, eb_opts, bld_popts, kBatchSize,
            [&](const gr::EventBatch& mb) { bld_writer.write_batch(mb); },
            false);
        bld_writer.set_run_metadata(
            sres.provenance.run, sres.provenance.start_unixtime, sres.provenance.run_comment);
        warn_on_acquisition(sres.container.acquisition, active_calib);
        warn_on_run_mismatch(active_calib, sres.provenance.run, true);
        warn_on_trigger_diagnostics(sres.trigger_summary, sres.provenance.stats.input_events);

        const auto rep = bld_writer.finalize();
        if (debug) {
            std::cerr << "[DEBUG] convert -> .bld: run=" << rep.run_number
                      << " start_unixtime=" << rep.run_unixtime
                      << " events=" << rep.exported_events
                      << " blocks=" << rep.blocks_written
                      << " leading_words=" << rep.v1190_leading_words
                      << " trailing_words=" << rep.synthesized_trailing_words
                      << " missing_ref_events=" << rep.missing_reference_events
                      << " bld_vdc_offset_ns=" << active_calib.bld_vdc_offset_ns << '\n';
        }
        return 0;
    }

    // 3. Target == .root (unified schema 2.0)
    if (!user_calib) {
        throw CliUsageError(missing_calib_hint("converting to .root"));
    }

#ifdef GR_HAS_ROOT_SINK
    const gr::DetectorCalib& active_calib = user_calib->calib;
    gr::PipelineOptions eff_popts = user_calib->pipeline_opts;
    // Priority: max(calib.conf, CLI)
    gr::SaveDetail detail = eff_popts.save_detail;
    if (all_tracks && static_cast<int>(detail) < static_cast<int>(gr::SaveDetail::Tracks)) {
        detail = gr::SaveDetail::Tracks;
    }
    if (full_detail && static_cast<int>(detail) < static_cast<int>(gr::SaveDetail::Full)) {
        detail = gr::SaveDetail::Full;
    }
    eff_popts.save_detail = detail;
    eff_popts.allow_run_mismatch = true;
    eff_popts.prune = gr::OutputPruneOptions{};

    gr::RootWriteOptions ropts{};
    ropts.allow_overwrite = force;
    ropts.source_input_path = in_path;
    ropts.detail = detail;
    ropts.pipeline_opts = eff_popts;
    gr::RootOutputWriter root_writer(out_path, active_calib, ropts);

    const auto eb_opts = gr::slicing_options(active_calib);

    constexpr std::size_t kBatchSize = 2048;
    auto res = gr::run_streaming_pipeline(
        in_path, active_calib, eb_opts, eff_popts, kBatchSize,
        [&](const gr::EventBatch& mb) { root_writer.write_batch(mb); },
        salvage);
    if (salvage && !res.container.index_complete && res.provenance.stats.input_events == 0) {
        throw std::runtime_error(
            "salvage recovered 0 complete events from " + in_path.string() +
            (res.container.salvage_reason.empty() ? "" : " (" + res.container.salvage_reason + ")"));
    }
    warn_on_acquisition(res.container.acquisition, active_calib);
    warn_on_run_mismatch(active_calib, res.provenance.run, true);
    warn_on_trigger_diagnostics(res.trigger_summary, res.provenance.stats.input_events);

    root_writer.finalize(res.provenance, res.trigger_summary, res.focal_x_spectrum, res.container);
    warn_on_drift_range(res.provenance.stats);
    if (salvage && !res.container.index_complete) {
        std::cerr << "[WARN] Salvaged " << res.container.recovered_events;
        if (res.container.declared_events_known) {
            std::cerr << " / " << res.container.declared_events << " declared";
        } else {
            std::cerr << " (declared total unknown)";
        }
        std::cerr << " events (" << res.container.verified_chunks
                  << " verified chunks; status=" << gr::grd_integrity_status_name(res.container.integrity)
                  << ", reason=" << res.container.salvage_reason;
        if (res.container.truncation_warning_offset.has_value()) {
            std::cerr << ", offset=" << *res.container.truncation_warning_offset;
        }
        std::cerr << ") into " << out_path.string() << '\n';
    }
    if (debug) {
        if (is_raw_nestdaq_format(in_fmt)) print_debug_trigger_and_fems(res.trigger_summary);
        print_debug_provenance(res.provenance, ropts.detail);
    }
    return (salvage && !res.container.index_complete) ? 3 : 0;
#else
    throw std::runtime_error("ROOT conversions (.root) require building gr-decode with -DGR_ENABLE_ROOT=ON");
#endif
}

int cmd_xt(const std::vector<std::string>& args) {
    for (const auto& a : args) {
        if (is_help_flag(a)) {
            print_xt_help(std::cout);
            return 0;
        }
    }

    fs::path calib_path;
    gr::XtGenConfig cfg{};
    cfg.method = gr::XtMethod::SmoothedIntegral;
    cfg.allow_run_mismatch = true;
    bool force = false;
    bool debug = false;
    bool seen_jobs = false;
    unsigned jobs = 1;
    std::vector<fs::path> pos;

    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto& a = args[i];
        if (a == "--calib") calib_path = require_arg_value(args, i, a);
        else if (a == "--method") {
            const std::string m = require_arg_value(args, i, a);
            if (m == "integral") cfg.method = gr::XtMethod::Integral;
            else if (m == "smoothed") cfg.method = gr::XtMethod::SmoothedIntegral;
            else if (m == "iterative") cfg.method = gr::XtMethod::ResidualIterative;
            else throw CliUsageError("unknown --method '" + m + "' (expected smoothed, integral, or iterative)");
        } else if (a == "--jobs") jobs = parse_jobs_cli(a, require_arg_value(args, i, a), seen_jobs);
        else if (is_force_flag(a)) force = true;
        else if (a == "--debug") debug = true;
        else if (!a.empty() && a[0] == '-') {
            throw CliUsageError("unknown option: " + a);
        } else {
            pos.emplace_back(a);
        }
    }
    if (pos.size() < 2) {
        throw CliUsageError("expected <in...> <out_dir>");
    }
    if (seen_jobs) gr::set_grd_jobs(jobs);

    const fs::path out_dir = pos.back();
    const std::vector<fs::path> in_paths(pos.begin(), pos.end() - 1);
    for (const auto& inp : in_paths) {
        const InputFormatKind in_fmt = detect_input_format(inp);
        if (in_fmt == InputFormatKind::Root) {
            throw CliUsageError("ROOT files (.root) cannot be used as 'xt' inputs; pass .grd, .dat, or .grraw");
        }
    }

    const gr::ResolvedCalibPath resolved = gr::resolve_calib_path(calib_path);
    if (resolved.source == gr::CalibSource::None) {
        throw CliUsageError(missing_calib_hint("gr-decode xt"));
    }
    if (debug) {
        std::cerr << "[DEBUG] calib_source=" << gr::calib_source_name(resolved.source)
                  << " calib_path=" << resolved.path.string() << '\n';
    }

    std::error_code sym_ec;
    if (fs::is_symlink(fs::symlink_status(out_dir, sym_ec))) {
        throw std::runtime_error("refusing to write X-t tables through symbolic link: " + out_dir.string());
    }
    if (fs::exists(out_dir)) {
        for (const auto& inp : in_paths) {
            std::error_code eq_ec;
            if (fs::exists(inp) && (fs::equivalent(inp, out_dir, eq_ec) || eq_ec)) {
                throw CliUsageError(
                    "refusing to overwrite input path with X-t output directory: " + out_dir.string());
            }
        }
        const fs::path calib_dir_check =
            fs::is_directory(resolved.path) ? resolved.path : resolved.path.parent_path();
        std::error_code eq_ec;
        if (!calib_dir_check.empty() && fs::exists(calib_dir_check) &&
            (fs::equivalent(calib_dir_check, out_dir, eq_ec) || eq_ec)) {
            throw CliUsageError(
                "refusing to overwrite active calibration directory in-place: " + out_dir.string());
        }
    }

    const auto cb = gr::load_calib(resolved.path);
    auto check_no_collision = [&](const fs::path& dst, const fs::path& protected_p, const char* what) {
        if (protected_p.empty()) return;
        std::error_code p_ec, d_ec;
        const bool p_exists = fs::exists(protected_p, p_ec);
        const bool d_exists = fs::exists(dst, d_ec);
        if (!p_exists && !p_ec) return;
        if (!d_exists && !d_ec) return;
        if (p_ec || d_ec) {
            throw CliUsageError(
                std::string("cannot verify output path safety for '") + dst.string() +
                "' against " + what + " '" + protected_p.string() + "'");
        }
        std::error_code eq_ec;
        if (fs::equivalent(dst, protected_p, eq_ec) || eq_ec) {
            throw CliUsageError(
                std::string("refusing to overwrite ") + what + " '" + protected_p.string() +
                "' with X-t output '" + dst.string() + "'");
        }
    };

    static constexpr std::array<const char*, 4> kXtNames{"x1.dat", "u1.dat", "x2.dat", "u2.dat"};
    for (const char* name : kXtNames) {
        const fs::path dst = out_dir / name;
        std::error_code ds_ec;
        const auto st = fs::symlink_status(dst, ds_ec);
        if (fs::is_symlink(st)) {
            throw std::runtime_error("refusing to write X-t table through symbolic link: " + dst.string());
        }
        if (ds_ec && ds_ec != std::errc::no_such_file_or_directory) {
            throw std::runtime_error("cannot inspect X-t output path '" + dst.string() + "': " + ds_ec.message());
        }
        for (const auto& inp : in_paths) {
            check_no_collision(dst, inp, "input file");
        }
        for (const auto& dp : cb.calib.drift_table_paths) {
            check_no_collision(dst, dp, "active drift table");
        }
    }

    for (const auto& input : in_paths) {
        if (gr::is_grd_file(input)) {
            warn_on_acquisition(gr::inspect_grd_file(input).acquisition, cb.calib);
        }
    }
    cfg.eval_pipeline_opts = cb.pipeline_opts;
    const auto res = gr::generate_and_evaluate_xt_streaming(
        gr::Span<const fs::path>(in_paths), cb.calib, cfg, 2048);
    for (std::uint64_t r : res.source_runs) {
        warn_on_run_mismatch(cb.calib, r, true);
    }

    gr::save_xt_tables(res, out_dir, force);

    const auto chk = gr::evaluate_xt_activation_safety(res);
    if (!chk.safe) {
        for (const auto& r : chk.reasons) {
            std::cerr << "[WARN] xt: " << r << '\n';
        }
    }
    if (debug) {
        std::cerr << gr::format_xt_comparison_table(res);
    }
    return 0;
}

int cmd_eval(const std::vector<std::string>& args) {
    for (const auto& a : args) {
        if (is_help_flag(a)) {
            print_eval_help(std::cout);
            return 0;
        }
    }

    fs::path calib_path;
    std::optional<double> thx_min_deg, thx_max_deg, y_min, y_max, x_min, x_max, kev_per_mm;
    bool has_corr = false;
    double c1 = 0.0;
    double c2 = 0.0;
    bool auto_corr = false, holdout = false;
    bool force = false;
    bool debug = false;
    bool seen_jobs = false;
    unsigned jobs = 1;
    fs::path out_plot, log_file;
    std::vector<fs::path> pos;

    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto& a = args[i];
        if (a == "--calib") calib_path = require_arg_value(args, i, a);
        else if (a == "--thx") {
            std::tie(thx_min_deg, thx_max_deg) = parse_range_cli(a, require_arg_value(args, i, a));
        } else if (a == "--y") {
            std::tie(y_min, y_max) = parse_range_cli(a, require_arg_value(args, i, a));
        } else if (a == "--x") {
            std::tie(x_min, x_max) = parse_range_cli(a, require_arg_value(args, i, a));
        } else if (a == "--corr") {
            std::tie(c1, c2) = parse_pair_cli(a, require_arg_value(args, i, a));
            has_corr = true;
        } else if (a == "--auto-corr") auto_corr = true;
        else if (a == "--holdout") holdout = true;
        else if (a == "--kev-per-mm") kev_per_mm = parse_double_cli(a, require_arg_value(args, i, a));
        else if (a == "--plot") out_plot = require_arg_value(args, i, a);
        else if (a == "--log") log_file = require_arg_value(args, i, a);
        else if (a == "--jobs") jobs = parse_jobs_cli(a, require_arg_value(args, i, a), seen_jobs);
        else if (is_force_flag(a)) force = true;
        else if (a == "--debug") debug = true;
        else if (a == "--a" || a == "--a-min" || a == "--a-max") {
            throw CliUsageError(a + " has been retired in v2.0; use --thx <min:max> [deg]");
        } else if (a == "--y-min" || a == "--y-max") {
            throw CliUsageError(a + " has been replaced by --y <min:max>");
        } else if (a == "--y-proj-z") {
            throw CliUsageError("--y-proj-z has been retired; set 'y_proj_z_mm' under [analysis] in calib.conf");
        } else if (a == "--c1" || a == "--c2") {
            throw CliUsageError(a + " has been replaced by --corr <c1,c2>");
        } else if (a == "--out") {
            throw CliUsageError("--out has been renamed to --plot <file.pdf|png|svg>");
        } else if (!a.empty() && a[0] == '-') {
            throw CliUsageError("unknown option: " + a);
        } else {
            pos.emplace_back(a);
        }
    }
    if (pos.size() != 1) {
        throw CliUsageError("expected exactly one <in> (.root / .grd / .dat / .grraw)");
    }
    if (has_corr && auto_corr) {
        throw CliUsageError("--corr <c1,c2> and --auto-corr cannot be combined");
    }
    if (kev_per_mm && *kev_per_mm <= 0.0) {
        throw CliUsageError("--kev-per-mm must be > 0");
    }
    if (seen_jobs) gr::set_grd_jobs(jobs);

#ifndef GR_HAS_ROOT_SINK
    (void)calib_path;
    (void)thx_min_deg;
    (void)thx_max_deg;
    (void)y_min;
    (void)y_max;
    (void)x_min;
    (void)x_max;
    (void)c1;
    (void)c2;
    (void)auto_corr;
    (void)holdout;
    (void)force;
    (void)debug;
    (void)out_plot;
    (void)log_file;
    throw std::runtime_error("'gr-decode eval' requires building gr-decode with -DGR_ENABLE_ROOT=ON");
#else
    const InputFormatKind in_fmt = detect_input_format(pos[0]);
    gr::EvalOptions eopts{};
    eopts.input_path = pos[0];

    if (in_fmt == InputFormatKind::Root) {
        if (!calib_path.empty()) {
            const auto cb = gr::load_calib(calib_path);
            eopts.calib_defaults = cb.pipeline_opts;
            if (debug) {
                std::cerr << "[DEBUG] calib_source=cli calib_path=" << calib_path.string() << '\n';
            }
        } else if (debug) {
            std::cerr << "[DEBUG] calib_source=gr_meta\n";
        }
    } else {
        const gr::ResolvedCalibPath resolved = gr::resolve_calib_path(calib_path);
        if (resolved.source == gr::CalibSource::None) {
            throw CliUsageError(missing_calib_hint("direct evaluation of '" + pos[0].string() + "'"));
        }
        if (debug) {
            std::cerr << "[DEBUG] calib_source=" << gr::calib_source_name(resolved.source)
                      << " calib_path=" << resolved.path.string() << '\n';
        }
        const auto cb = gr::load_calib(resolved.path);
        if (in_fmt == InputFormatKind::Grd) {
            warn_on_acquisition(gr::inspect_grd_file(pos[0]).acquisition, cb.calib);
        }
        eopts.direct_calib = cb.calib;
        eopts.calib_defaults = cb.pipeline_opts;
    }

    eopts.thx_min_deg = thx_min_deg;
    eopts.thx_max_deg = thx_max_deg;
    eopts.y_min_mm = y_min;
    eopts.y_max_mm = y_max;
    eopts.x_min_mm = x_min;
    eopts.x_max_mm = x_max;
    eopts.kev_per_mm = kev_per_mm;
    eopts.c1 = c1;
    eopts.c2 = c2;
    eopts.auto_corr = auto_corr;
    eopts.holdout = holdout;
    eopts.allow_overwrite = force;
    eopts.out_plot = out_plot;
    eopts.log_file = log_file;

    try {
        (void)gr::evaluate_resolution(eopts, std::cout);
    } catch (const std::invalid_argument& ia) {
        throw CliUsageError(ia.what());
    }
    return 0;
#endif
}

#ifdef GR_ARTEMIS_ONLINE_DATA
// Keep the optional Artemis libraries out of all other commands. No shell
// command string is constructed; the Redis helper also execs the monitor.
[[noreturn]] void launch_artemis(const std::string& endpoint, const std::string& replay,
                                fs::path workdir, const fs::path& calib, const fs::path& output,
                                std::uint16_t port) {
    if (workdir.empty()) {
        if (const char* v = std::getenv("ART_WORKDIR")) workdir = v;
    }
    if (workdir.empty() || !fs::is_regular_file(workdir / "hist/gr/basic.hist.yaml") ||
        !fs::is_regular_file(workdir / "hist/gr/correlations.hist.yaml"))
        throw CliUsageError("E593 requires --workdir or ART_WORKDIR with hist/gr projections");
    const auto resolved = gr::resolve_calib_path(calib);
    auto config = resolved.path;
    if (resolved.source == gr::CalibSource::None || resolved.source == gr::CalibSource::Bundled) {
        if (const char* v = std::getenv("GR_E593_CALIB"); v && *v) config = v;
    }
    if (config.empty() || !fs::exists(config))
        throw CliUsageError("E593 requires --calib or an existing default calibration");
    if (!output.empty() && fs::exists(output))
        throw std::runtime_error("output already exists: " + output.string());

    const auto dir = fs::canonical("/proc/self/exe").parent_path();
    const bool installed = fs::exists(dir / "gr-decode-artemis-online");
    const auto data = installed ? dir / GR_ARTEMIS_ONLINE_DATA : dir / "tools/artemis";
    auto monitor = (installed ? dir : data) / "gr-decode-artemis-online";
    if (const auto* v = std::getenv("GR_ARTEMIS_ONLINE_BIN"); v && *v) monitor = v;
    if (::access(monitor.c_str(), X_OK) != 0 || !fs::is_regular_file(monitor))
        throw std::runtime_error("cannot run " + monitor.string());
    std::vector<std::string> command;
    if (endpoint.empty() && replay.empty())
        command = {"/bin/bash", (data / "discover.sh").string()};
    command.insert(command.end(), {monitor.string(), "--workdir", workdir.string(),
                   "--profile", (data / "e593-full.artprofile").string(), "--calib", config.string(),
                   "--port", std::to_string(port)});
    if (!endpoint.empty()) command.insert(command.end(), {"--endpoint", endpoint});
    if (!replay.empty()) command.insert(command.end(), {"--replay", replay});
    if (!output.empty()) command.insert(command.end(), {"--output", output.string()});
    std::vector<char*> argv;
    for (auto& arg : command) argv.push_back(arg.data());
    argv.push_back(nullptr);
    ::execv(argv.front(), argv.data());
    throw std::system_error(errno, std::generic_category(), "cannot start " + command.front());
}
#endif

int cmd_online(const std::vector<std::string>& args) {
    for (const auto& a : args) {
        if (is_help_flag(a)) {
            print_online_help(std::cout);
            return 0;
        }
    }

    if (std::find(args.begin(), args.end(), "") != args.end())
        throw CliUsageError("online arguments must not be empty");
    fs::path save_capture_path, calib_path;
    fs::path workdir, output;
    std::string replay;
    bool artemis = false, port_set = false;
    std::uint16_t http_port = 8080;
    bool use_pull = false, sampled = false;
    bool no_calib = false;
    bool force = false;
    bool debug = false;
    std::vector<std::string> pos;

    for (std::size_t i = 0; i < args.size(); ++i) {
        const auto& a = args[i];
        if (a == "--save") save_capture_path = require_arg_value(args, i, a);
        else if (a == "--artemis") artemis = true;
        else if (a == "--endpoint") {
            artemis = true;
            pos.push_back(require_arg_value(args, i, a));
        } else if (a == "--workdir") workdir = require_arg_value(args, i, a);
        else if (a == "--output") output = require_arg_value(args, i, a);
        else if (a == "--replay") replay = require_arg_value(args, i, a);
        else if (a == "--port") {
            port_set = true;
            const auto p = parse_u32_cli(a, require_arg_value(args, i, a));
            if (p > 65535u) throw CliUsageError("--port must be in 0..65535");
            http_port = static_cast<std::uint16_t>(p);
        } else if (a == "--calib") calib_path = require_arg_value(args, i, a);
        else if (a == "--no-calib") no_calib = true;
        else if (a == "--pull") use_pull = true;
        else if (a == "--sampled") sampled = true;
        else if (a == "--pubsub") {
            throw CliUsageError(
                "--pubsub has been retired: SUB (PUB/SUB) is now the default for 'gr-decode online' "
                "(pass --pull only for PUSH/PULL sockets)");
        } else if (is_force_flag(a)) force = true;
        else if (a == "--debug") debug = true;
        else if (!a.empty() && a[0] == '-') {
            throw CliUsageError("unknown option: " + a);
        } else {
            pos.push_back(a);
        }
    }
    if (pos.size() > 1 || (!pos.empty() && pos.front().empty()))
        throw CliUsageError("expected one non-empty <zmq_endpoint>");
    if (pos.empty() || artemis || !replay.empty() || !workdir.empty() || !output.empty()) {
        if (no_calib || use_pull || sampled || force || debug || !save_capture_path.empty())
            throw CliUsageError("standard DQM options require a positional endpoint without Artemis options");
        if (!replay.empty() && (!pos.empty() || output.empty() || port_set))
            throw CliUsageError("--replay requires --output and cannot use an endpoint or --port");
        if (port_set && http_port == 0)
            throw CliUsageError("Artemis --port must be in 1..65535");
#ifdef GR_ARTEMIS_ONLINE_DATA
        launch_artemis(pos.empty() ? "" : pos.front(), replay, workdir, calib_path,
                       output, port_set ? http_port : 5955);
#else
        throw std::runtime_error("E593 JSROOT requires a Linux build with ONLINE, ROOT, ARTEMIS, RHTTP and arthist");
#endif
    }
    if (no_calib && !calib_path.empty()) {
        throw CliUsageError("--calib and --no-calib cannot be combined");
    }

#ifndef GR_HAS_ONLINE
    (void)save_capture_path;
    (void)calib_path;
    (void)http_port;
    (void)use_pull;
    (void)sampled;
    (void)no_calib;
    (void)force;
    (void)debug;
    throw std::runtime_error("online monitoring requires building gr-decode with -DGR_ENABLE_ONLINE=ON");
#else
    gr::OnlineDqmOptions mopts{};
    mopts.zmq_endpoint = pos[0];
    mopts.raw_capture_output = save_capture_path;
    mopts.is_sampled_stream = sampled;
    mopts.http_port = http_port;
    mopts.allow_overwrite = force;
    mopts.pattern = use_pull ? gr::ZmqPattern::PushPull : gr::ZmqPattern::PubSub;

    std::optional<gr::CalibConfig> cb;
    if (!no_calib) {
        const gr::ResolvedCalibPath resolved = gr::resolve_calib_path(calib_path);
        if (resolved.source == gr::CalibSource::Cli) {
            cb = gr::load_calib(resolved.path);
            mopts.calib = &cb->calib;
            mopts.pipeline_opts = cb->pipeline_opts;
            if (debug) {
                std::cerr << "[DEBUG] calib_source=cli calib_path=" << resolved.path.string() << '\n';
            }
        } else if (resolved.source != gr::CalibSource::None) {
            try {
                cb = gr::load_calib(resolved.path);
                mopts.calib = &cb->calib;
                mopts.pipeline_opts = cb->pipeline_opts;
                if (debug) {
                    std::cerr << "[DEBUG] calib_source=" << gr::calib_source_name(resolved.source)
                              << " calib_path=" << resolved.path.string() << '\n';
                }
            } catch (const std::exception& ex) {
                std::cerr << "[WARN] Ignoring unreadable default calibration '"
                          << resolved.path.string() << "' ("
                          << gr::calib_source_name(resolved.source)
                          << "): " << ex.what() << "; starting without calibration.\n";
            }
        } else if (debug) {
            std::cerr << "[DEBUG] calib_source=none\n";
        }
    } else if (debug) {
        std::cerr << "[DEBUG] calib_source=disabled (--no-calib)\n";
    }

    g_sigint.store(false);
    std::signal(SIGINT, on_sigint);
    gr::OnlineDqmSession session(mopts);
    session.start();

    std::cerr << "Listening on http://127.0.0.1:" << session.bound_http_port()
              << "/ (ZMQ: " << session.bound_zmq_endpoint()
              << ", pattern: " << (use_pull ? "PULL" : "SUB")
              << "; press Ctrl+C to stop)\n";

    while (!g_sigint.load()) {
        if (const auto ferr = session.fatal_error(); ferr.has_value()) {
            session.stop();
            std::cerr << "gr-decode online: " << *ferr << '\n';
            return 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    session.stop();
    if (const auto ferr = session.fatal_error(); ferr.has_value()) {
        std::cerr << "gr-decode online: " << *ferr << '\n';
        return 1;
    }
    if (debug) {
        const auto snap = session.snapshot();
        std::cerr << "[DEBUG] online stopped: messages=" << snap.lifetime_messages
                  << " events=" << snap.lifetime_events
                  << " good_tracks=" << snap.lifetime_good_tracks
                  << " capture_bytes=" << snap.raw_capture_bytes
                  << " sequence_gaps=" << snap.sequence_gaps << '\n';
    }
    return 0;
#endif
}

int cmd_config(const std::vector<std::string>& args) {
    for (const auto& a : args) {
        if (is_help_flag(a)) {
            print_config_help(std::cout);
            return 0;
        }
    }

    const fs::path cfg_file = gr::user_calib_config_file();
    if (args.empty()) {
        const gr::ResolvedCalibPath active = gr::resolve_calib_path({});
        const auto saved = gr::read_user_default_calib();
        std::cout << "Active calib:  ";
        if (active.source != gr::CalibSource::None) {
            std::cout << active.path.string() << " (source: " << gr::calib_source_name(active.source) << ")\n";
        } else {
            std::cout << "(not set)\n";
        }
        std::cout << "User default:  " << (saved ? saved->string() : std::string("(not set)")) << '\n'
                  << "Config file:   " << (cfg_file.empty() ? std::string("(unavailable)") : cfg_file.string()) << '\n';
        return 0;
    }

    const std::string& action = args[0];
    if (action == "set-calib") {
        if (args.size() != 2) {
            throw CliUsageError("expected: gr-decode config set-calib <dir|conf>");
        }
        if (cfg_file.empty()) {
            throw std::runtime_error("cannot determine config file path (neither XDG_CONFIG_HOME nor HOME is set)");
        }
        const fs::path raw_target(args[1]);
        std::error_code ec;
        const fs::path abs_target = fs::weakly_canonical(fs::absolute(raw_target, ec), ec);
        if (ec || abs_target.empty()) {
            throw std::runtime_error("cannot resolve calibration path: " + args[1]);
        }
        (void)gr::load_calib(abs_target);

        gr::AtomicOutputFile staging(cfg_file, true);
        staging.close_descriptor_keep_temp();
        {
            std::ofstream out(staging.temp_path(), std::ios::binary | std::ios::trunc);
            if (!out) {
                staging.abort();
                throw std::runtime_error("cannot write config file: " + cfg_file.string());
            }
            out << abs_target.string() << '\n';
            if (!out.good()) {
                staging.abort();
                throw std::runtime_error("failed writing config file: " + cfg_file.string());
            }
        }
        staging.commit();
        std::cout << "Default calib: " << abs_target.string() << '\n';
        return 0;
    }

    if (action == "unset-calib") {
        if (args.size() != 1) {
            throw CliUsageError("expected: gr-decode config unset-calib");
        }
        if (!cfg_file.empty()) {
            std::error_code ec;
            fs::remove(cfg_file, ec);
            if (ec) {
                throw std::runtime_error("cannot remove config file '" + cfg_file.string() + "': " + ec.message());
            }
        }
        std::cout << "Default calib unset.\n";
        return 0;
    }

    throw CliUsageError("unknown config action '" + action + "' (expected: set-calib or unset-calib)");
}

void print_version() {
#ifdef GR_HAS_ROOT_SINK
    constexpr const char* kRoot = "ON";
#else
    constexpr const char* kRoot = "OFF";
#endif
#ifdef GR_HAS_ONLINE
    constexpr const char* kOnline = "ON";
#else
    constexpr const char* kOnline = "OFF";
#endif
    std::cout << gr::kSoftwareVersion << " (C++17, ROOT=" << kRoot << ", ONLINE=" << kOnline << ")\n";
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_top_help(std::cerr);
        return 2;
    }
    const std::string sub = argv[1];
    if (sub == "-h" || sub == "--help") {
        print_top_help(std::cout);
        return 0;
    }
    if (sub == "-V" || sub == "--version") {
        print_version();
        return 0;
    }

    std::vector<std::string> args(argv + 2, argv + argc);
    try {
        std::ios::sync_with_stdio(false);
        if (sub == "inspect") return cmd_inspect(args);
        if (sub == "convert") return cmd_convert(args);
        if (sub == "xt") return cmd_xt(args);
        if (sub == "eval") return cmd_eval(args);
        if (sub == "online") return cmd_online(args);
        if (sub == "config") return cmd_config(args);

        std::cerr << "gr-decode: unknown command '" << sub
                  << "' (expected: inspect, convert, xt, eval, online, or config)\n";
        print_top_help(std::cerr);
        return 2;
    } catch (const CliUsageError& uex) {
        std::cerr << "gr-decode " << sub << ": " << uex.what()
                  << "\nRun 'gr-decode " << sub << " --help' for usage.\n";
        return 2;
    } catch (const std::exception& ex) {
        std::cerr << "gr-decode " << sub << ": " << ex.what() << '\n';
        return 1;
    }
}
