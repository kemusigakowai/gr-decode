#pragma once

#ifndef GR_DETAIL_DEF
#define GR_DETAIL_DEF
#endif

#include "../calib.hpp"
#include "sha256.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace gr {
namespace detail::calib {

inline constexpr double kPi = detail_math::kPi;

inline void require(bool ok, const std::string& msg) {
    if (!ok) throw std::runtime_error(msg);
}

inline std::string trim(std::string s) {
    if (const auto hash = s.find('#'); hash != std::string::npos) {
        s.resize(hash);
    }
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

inline bool parse_bool(const std::string& ctx, const std::string& key, const std::string& raw) {
    std::string s = raw;
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    if (s == "true" || s == "1" || s == "yes" || s == "on") return true;
    if (s == "false" || s == "0" || s == "no" || s == "off") return false;
    throw std::invalid_argument(ctx + ": invalid boolean '" + raw + "' for '" + key + "'");
}

inline int parse_strict_int(const std::string& ctx, const std::string& key, const std::string& v) {
    if (v.empty()) throw std::invalid_argument(ctx + ": empty value for '" + key + "'");
    std::size_t idx = 0;
    int out = 0;
    try {
        out = std::stoi(v, &idx, 0);
    } catch (const std::exception&) {
        throw std::invalid_argument(ctx + ": invalid integer '" + v + "' for '" + key + "'");
    }
    if (idx != v.size()) {
        throw std::invalid_argument(ctx + ": invalid integer '" + v + "' for '" + key + "'");
    }
    return out;
}

inline std::uint64_t parse_strict_u64(const std::string& ctx, const std::string& key, const std::string& v) {
    if (v.empty() || v[0] == '-') {
        throw std::invalid_argument(ctx + ": invalid unsigned integer '" + v + "' for '" + key + "'");
    }
    std::size_t idx = 0;
    unsigned long long out = 0;
    try {
        out = std::stoull(v, &idx, 0);
    } catch (const std::exception&) {
        throw std::invalid_argument(ctx + ": invalid unsigned integer '" + v + "' for '" + key + "'");
    }
    if (idx != v.size()) {
        throw std::invalid_argument(ctx + ": invalid unsigned integer '" + v + "' for '" + key + "'");
    }
    return static_cast<std::uint64_t>(out);
}

inline double parse_strict_double(const std::string& ctx, const std::string& key, const std::string& v) {
    if (v.empty()) throw std::invalid_argument(ctx + ": empty value for '" + key + "'");
    std::size_t idx = 0;
    double out = 0.0;
    try {
        out = std::stod(v, &idx);
    } catch (const std::exception&) {
        throw std::invalid_argument(ctx + ": invalid number '" + v + "' for '" + key + "'");
    }
    if (idx != v.size() || !std::isfinite(out)) {
        throw std::invalid_argument(ctx + ": invalid number '" + v + "' for '" + key + "'");
    }
    return out;
}

inline std::pair<double, double> parse_range_double(const std::string& ctx,
                                                    const std::string& key,
                                                    const std::string& v) {
    const auto colon = v.find(':');
    if (colon == std::string::npos || v.find(':', colon + 1) != std::string::npos) {
        throw std::invalid_argument(ctx + ": expected <min>:<max> for '" + key + "', got '" + v + "'");
    }
    const double lo = parse_strict_double(ctx, key, trim(v.substr(0, colon)));
    const double hi = parse_strict_double(ctx, key, trim(v.substr(colon + 1)));
    if (!(lo < hi)) {
        throw std::invalid_argument(ctx + ": '" + key + "' requires min < max, got '" + v + "'");
    }
    return {lo, hi};
}

inline HistAxis parse_axis(const std::string& ctx,
                           const std::string& key,
                           const std::string& v,
                           std::size_t default_nbins) {
    std::string range_part = v;
    std::size_t nbins = default_nbins;
    const auto slash = v.find('/');
    if (slash != std::string::npos) {
        if (v.find('/', slash + 1) != std::string::npos) {
            throw std::invalid_argument(
                ctx + ": expected <min>:<max>[/<nbins>] for '" + key + "', got '" + v + "'");
        }
        range_part = trim(v.substr(0, slash));
        const std::string nb_str = trim(v.substr(slash + 1));
        const std::uint64_t nb = parse_strict_u64(ctx, key, nb_str);
        if (nb < 1 || nb > 100000ull) {
            throw std::invalid_argument(
                ctx + ": bin count for '" + key + "' must be in 1..100000, got '" + nb_str + "'");
        }
        nbins = static_cast<std::size_t>(nb);
    }
    const auto [lo, hi] = parse_range_double(ctx, key, range_part);
    return HistAxis{lo, hi, nbins};
}

inline std::pair<std::size_t, std::size_t> parse_range_size(const std::string& ctx,
                                                            const std::string& key,
                                                            const std::string& v) {
    const auto colon = v.find(':');
    if (colon == std::string::npos || v.find(':', colon + 1) != std::string::npos) {
        throw std::invalid_argument(ctx + ": expected <min>:<max> for '" + key + "', got '" + v + "'");
    }
    const std::uint64_t lo = parse_strict_u64(ctx, key, trim(v.substr(0, colon)));
    const std::uint64_t hi = parse_strict_u64(ctx, key, trim(v.substr(colon + 1)));
    if (lo < 1 || lo > hi) {
        throw std::invalid_argument(ctx + ": '" + key + "' requires 1 <= min <= max, got '" + v + "'");
    }
    return {static_cast<std::size_t>(lo), static_cast<std::size_t>(hi)};
}

inline std::pair<int, int> parse_trigger_window(const std::string& ctx,
                                                const std::string& key,
                                                const std::string& v) {
    const auto colon = v.find(':');
    if (colon == std::string::npos || v.find(':', colon + 1) != std::string::npos) {
        throw std::invalid_argument(
            ctx + ": expected <-before>:<after> for '" + key + "', got '" + v + "'");
    }
    const int lo = parse_strict_int(ctx, key, trim(v.substr(0, colon)));
    const int hi = parse_strict_int(ctx, key, trim(v.substr(colon + 1)));
    if (lo > 0 || hi < 0) {
        throw std::invalid_argument(
            ctx + ": '" + key + "' requires min <= 0 and max >= 0 (e.g. -125:125), got '" + v + "'");
    }
    return {-lo, hi};
}

inline std::array<std::array<double, 4>, 4> invert_4x4(std::array<std::array<double, 4>, 4> h) {
    std::array<std::array<double, 8>, 4> aug{};
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) aug[i][j] = h[i][j];
        aug[i][4 + i] = 1.0;
    }
    for (int i = 0; i < 4; ++i) {
        int pivot = i;
        for (int j = i + 1; j < 4; ++j) {
            if (std::abs(aug[j][i]) > std::abs(aug[pivot][i])) pivot = j;
        }
        require(std::abs(aug[pivot][i]) >= 1e-12, "singular four-plane GR geometry matrix");
        if (pivot != i) std::swap(aug[i], aug[pivot]);
        const double scale = aug[i][i];
        for (int c = 0; c < 8; ++c) aug[i][c] /= scale;
        for (int r = 0; r < 4; ++r) {
            if (r == i) continue;
            const double factor = aug[r][i];
            for (int c = 0; c < 8; ++c) {
                aug[r][c] -= factor * aug[i][c];
            }
        }
    }
    std::array<std::array<double, 4>, 4> inv{};
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) inv[i][j] = aug[i][4 + j];
    }
    return inv;
}

struct RawPlaneYaml {
    int nwire{0};
    double z{0.0};
    double cell_size{0.0};
    double angle{0.0};
    double center{0.0}; // 1-based value from plane.yaml (converted to 0-based center_wire)
    bool present{false};
    bool has_z{false};
    bool has_nwire{false};
    bool has_cell_size{false};
    bool has_angle{false};
    bool has_center{false};
};

inline std::filesystem::path resolve_calib_file_path(const std::filesystem::path& dir,
                                                     const std::string& explicit_name,
                                                     const char* primary_name,
                                                     const char* legacy_fallback,
                                                     std::string& chosen_label) {
    if (!explicit_name.empty()) {
        std::filesystem::path p(explicit_name);
        chosen_label = explicit_name;
        return p.is_absolute() ? p : (dir / p);
    }
    const std::filesystem::path p_primary = dir / primary_name;
    if (std::filesystem::exists(p_primary)) {
        chosen_label = primary_name;
        return p_primary;
    }
    if (legacy_fallback && legacy_fallback[0] != '\0') {
        const std::filesystem::path p_legacy = dir / legacy_fallback;
        if (std::filesystem::exists(p_legacy)) {
            chosen_label = legacy_fallback;
            return p_legacy;
        }
    }
    chosen_label = primary_name;
    return p_primary;
}

inline std::array<int, 4> parse_vdc_offsets(const std::string& ctx, const std::string& value) {
    std::array<int, 4> starts{};
    std::size_t pos = 0;
    for (std::size_t i = 0; i < starts.size(); ++i) {
        const auto end = value.find(',', pos);
        const auto token = trim(value.substr(pos, end - pos));
        const auto result = std::from_chars(token.data(), token.data() + token.size(), starts[i]);
        if ((end == std::string::npos) != (i + 1 == starts.size()) ||
            result.ec != std::errc{} || result.ptr != token.data() + token.size() ||
            starts[i] < 0 || starts[i] >= 800) {
            throw std::invalid_argument(ctx + ": vdc_id_offsets requires four decimal IDs in 0..799 (X1,U1,X2,U2)");
        }
        if (end != std::string::npos) pos = end + 1;
    }
    if (!valid_vdc_offsets(starts)) {
        throw std::invalid_argument(ctx + ": vdc_id_offsets must cover 0..799 in X1,U1,X2,U2 order "
                                    "(192,208,192,208 wires) without gaps or overlaps");
    }
    return starts;
}

// Compile the four-column GR map (0-based wire numbering: X1/X2 0..191, U1/U2 0..207)
// into direct FEM/channel lookup tables.
inline std::array<std::set<int>, 4> read_wiring(DetectorCalib& calib,
                                                const std::filesystem::path& path) {
    std::ifstream input(path);
    require(bool(input), "cannot open GR map: " + path.string());
    std::array<std::set<int>, 4> ids;
    std::map<std::pair<int, int>, unsigned> logical;
    std::map<std::pair<int, int>, unsigned> physical;
    std::string line;
    unsigned line_no = 0;
    while (std::getline(input, line)) {
        ++line_no;
        if (line_no == 1 && line.compare(0, 3, "\xef\xbb\xbf") == 0) line.erase(0, 3);
        std::istringstream row(trim(line));
        std::string det, element, geo, ch, extra;
        if (!(row >> det)) continue;
        const auto where = path.string() + ":" + std::to_string(line_no) + ": ";
        require((row >> element >> geo >> ch) && !(row >> extra),
                where + "expected detector element geo channel");
        auto number = [&](std::string_view text, int limit, int base = 10) {
            unsigned value{};
            const auto result = std::from_chars(text.data(), text.data() + text.size(), value, base);
            require(result.ec == std::errc{} && result.ptr == text.data() + text.size() &&
                        value <= static_cast<unsigned>(limit),
                    where + "invalid number or out of range: " + std::string(text));
            return static_cast<int>(value);
        };
        auto range = [&](std::string_view text, int limit) {
            const auto sep = text.find('-');
            const int first = number(text.substr(0, sep), limit);
            return std::make_pair(first, sep == text.npos ? first : number(text.substr(sep + 1), limit));
        };
        require(geo.size() >= 3 && geo.size() <= 6 && geo[0] == '0' && (geo[1] == 'x' || geo[1] == 'X'),
                where + "expected a hexadecimal GEO");
        const auto addr = number(std::string_view(geo).substr(2), 65535, 16);
        const auto it = calib.geo_to_slot.find(static_cast<std::uint32_t>(addr));
        require(it != calib.geo_to_slot.end(), where + "unknown GEO " + geo);
        const auto slot = it->second;
        const auto type = calib.expected_fems[slot].fem_type;
        require(type == 1 || type == 2 || type == 3 || type == 5 || type == 6 || type == 7,
                where + "unsupported FEM type");
        const auto [start, end] = range(ch, type == 6 ? 255 : 127);
        SignalGroup group{};
        int first = 0, last = 0;
        if (det == "rf") {
            require(element == "0", where + "only rf 0 is allowed");
            group = SignalGroup::Rf;
        } else if (det == "vdc.x1" || det == "vdc.u1" || det == "vdc.x2" || det == "vdc.u2") {
            group = SignalGroup::VdcChamber;
            const int plane = 2 * (det[5] - '1') + (det[4] == 'u');
            const auto [lo, hi] = range(element, kWireCounts[static_cast<std::size_t>(plane)] - 1);
            require(lo <= hi, where + "reverse the physical channel range instead");
            first = calib.plane_wire_starts[static_cast<std::size_t>(plane)] + lo;
            last = calib.plane_wire_starts[static_cast<std::size_t>(plane)] + hi;
        } else {
            require(det.size() == 11 && (det.compare(0, 10, "pla_str.ps") == 0 ||
                                         det.compare(0, 10, "pla_att.ps") == 0) &&
                        det[10] >= '1' && det[10] <= '3',
                    where + "invalid detector " + det);
            require(element == "L" || element == "R" || element == "L-R",
                    where + "expected L, R or L-R");
            group = det[4] == 's' ? SignalGroup::PlasticStraight : SignalGroup::PlasticAttenuated;
            first = 2 * (det[10] - '1') + (element == "R");
            last = first + (element == "L-R");
        }
        require(last - first == std::abs(end - start), where + "unequal range lengths");
        const int g = static_cast<int>(group);
        int channel = start;
        for (int id = first; id <= last; ++id, channel += (end >= start ? 1 : -1)) {
            const auto check = [&](auto& table, int key, int index, const char* kind) {
                const auto [pos, ok] = table.emplace(std::make_pair(key, index), line_no);
                if (!ok) {
                    throw std::runtime_error(where + "duplicate " + kind + " (first at line " +
                                             std::to_string(pos->second) + ")");
                }
            };
            check(logical, g, id, "logical element");
            check(physical, addr, channel, "electronics channel");
            if (group == SignalGroup::Rf && !calib.rf_enabled) continue;
            ids[static_cast<std::size_t>(g)].insert(id);
            calib.fem_channels[slot][static_cast<std::size_t>(channel)] = ChannelMapEntry{g, id};
        }
    }
    require(!input.bad() && !logical.empty(), "empty or unreadable map: " + path.string());
    return ids;
}

struct ParsedCalibConf {
    // [detector]
    std::optional<std::array<int, 4>> vdc_id_offsets;
    std::filesystem::path calib_dir{};
    std::filesystem::path xt_dir{};
    bool runs_specified{false};
    bool allow_any_run{true};
    std::vector<RunRange> applicable_runs{};
    std::vector<FemExpectation> fems{};
    bool rf_enabled{true};
    bool hbf_order{false};
    bool full_hbf{false};
    std::optional<FullHardwareTrigger> full_trigger{};
    int trigger_before_4ns{125};
    int trigger_after_4ns{125};
    int pl_ref_left_id{2};
    int pl_ref_right_id{3};
    double pl_coincidence_ns{50.0};
    double vdc_dt_min_ns{-250.0};
    double vdc_dt_max_ns{50.0};
    std::size_t vdc_dt_nbins{1500};
    double bld_vdc_offset_ns{0.0};
    CalibFileNames file_names{};

    // [analysis]
    SaveDetail save_detail{SaveDetail::Summary};
    double cluster_time_window_ns{200.0};
    std::size_t cluster_min_hits{2};
    std::size_t cluster_max_hits{6};
    std::size_t cluster_min_wires{3};
    double track_seed_window_ns{10.0};
    double track_max_ssr{10.0};
    double thx_min_deg{-45.0};
    double thx_max_deg{45.0};
    double y_proj_z_mm{0.0};
    double y_min_mm{-1000.0};
    double y_max_mm{1000.0};
    double kev_per_mm{34.6};
    double central_momentum_mev_c{0.0};
    double particle_mass_mev{0.0};
    double focal_dispersion_mm_per_pct{218.51};

    // [hist]
    HistConfig hist{};
    bool focal_x_explicit{false};
    bool focal_x_2d_explicit{false};
};

inline const char* expected_section_for_key(const std::string& k) noexcept {
    if (k == "calib_dir" || k == "xt_dir" || k == "runs" || k == "fems" ||
        k == "hbf_order" || k == "full_trigger" ||
        k == "trigger_window_4ns" || k == "pl_ref" || k == "pl_coincidence_ns" ||
        k == "vdc_dt_ns" || k == "bld_vdc_offset_ns" ||
        k == "map" || k == "vdc_id_offsets" ||
        k == "vdc_tcal" || k == "pla_str_tcal" || k == "pla_att_tcal" || k == "rf_tcal") {
        return "detector";
    }
    if (k == "rf" || k == "save_detail" ||
        k == "cluster_time_window_ns" || k == "cluster_hits" || k == "cluster_min_wires" ||
        k == "track_seed_window_ns" || k == "track_max_ssr" ||
        k == "thx_gate_deg" || k == "y_proj_z_mm" || k == "y_gate_mm" ||
        k == "kev_per_mm" ||
        k == "central_momentum_mev_c" || k == "particle_mass_mev" ||
        k == "focal_dispersion_mm_per_pct") {
        return "analysis";
    }
    if (k == "enabled" ||
        k == "focal_x_mm" || k == "focal_x_2d_mm" || k == "focal_y_mm" ||
        k == "focal_thx_deg" || k == "focal_thy_deg" ||
        k == "vdc_raw_t_ns" || k == "vdc_dt_2d_ns" || k == "vdc_q" ||
        k == "pla_str_q" || k == "pla_att_q" ||
        k == "pla_tdiff_ns" || k == "pla_qdiff" || k == "rf_t_ns") {
        return "hist";
    }
    return "";
}

inline const char* retired_key_guidance(const std::string& k) noexcept {
    if (k == "a_gate") {
        return "retired in v2.0; use 'thx_gate_deg = <min>:<max>' [deg] under [analysis]";
    }
    if (k == "focal_a") {
        return "retired in v2.0; use 'focal_thx_deg = <min>:<max>[/<nbins>]' [deg] under [hist]";
    }
    if (k == "focal_b") {
        return "retired in v2.0; use 'focal_thy_deg = <min>:<max>[/<nbins>]' [deg] under [hist]";
    }
    if (k == "dispersion_mm_per_percent") {
        return "retired in v2.0; use 'focal_dispersion_mm_per_pct = <signed non-zero mm/%>' under [analysis] (default 218.51 = 154.51*sqrt(2))";
    }
    if (k == "legacy_artemis_mode") {
        return "removed in v2.0; tracking is now unconditionally deterministic without dithering";
    }
    if (k == "vdc_dt_min_ns" || k == "vdc_dt_max_ns") {
        return "use 'vdc_dt_ns = <min>:<max>[/<nbins>]' under [detector]";
    }
    if (k == "trigger_before_4ns" || k == "trigger_after_4ns") {
        return "use 'trigger_window_4ns = <-before>:<after>' under [detector]";
    }
    if (k == "pl_ref_left_id" || k == "pl_ref_right_id") {
        return "use 'pl_ref = ps2' under [detector]";
    }
    if (k == "cluster_min_hits" || k == "cluster_max_hits") {
        return "use 'cluster_hits = <min>:<max>' under [analysis]";
    }
    if (k == "a_min" || k == "a_max") {
        return "use 'thx_gate_deg = <min>:<max>' [deg] under [analysis]";
    }
    if (k == "y_min_mm" || k == "y_max_mm") {
        return "use 'y_gate_mm = <min>:<max>' under [analysis]";
    }
    return nullptr;
}

inline void parse_runs_spec(const std::string& ctx, const std::string& val, ParsedCalibConf& dst) {
    if (val.empty() || val == "*" || val == "any") {
        dst.runs_specified = false;
        dst.allow_any_run = true;
        dst.applicable_runs.clear();
        return;
    }
    std::vector<RunRange> ranges;
    std::istringstream ss(val);
    std::string item;
    while (std::getline(ss, item, ',')) {
        item = trim(item);
        if (item.empty()) continue;
        const auto dash = item.find('-');
        if (dash == std::string::npos) {
            const std::uint64_t r = parse_strict_u64(ctx, "runs", item);
            ranges.push_back(RunRange{r, r});
        } else {
            const std::uint64_t a = parse_strict_u64(ctx, "runs", trim(item.substr(0, dash)));
            const std::uint64_t b = parse_strict_u64(ctx, "runs", trim(item.substr(dash + 1)));
            if (a > b) {
                throw std::invalid_argument(ctx + ": invalid 'runs' range '" + item + "' (start > end)");
            }
            ranges.push_back(RunRange{a, b});
        }
    }
    if (ranges.empty()) {
        throw std::invalid_argument(ctx + ": 'runs' list contains no valid run numbers");
    }
    dst.runs_specified = true;
    dst.allow_any_run = false;
    dst.applicable_runs = std::move(ranges);
}

inline std::vector<FemExpectation> parse_fems_spec(const std::string& ctx, const std::string& val) {
    std::vector<FemExpectation> out;
    std::set<std::uint32_t> seen_ids;
    std::set<std::uint32_t> seen_geos;
    std::istringstream ss(val);
    std::string item;
    while (std::getline(ss, item, ',')) {
        item = trim(item);
        if (item.empty()) continue;
        const auto colon = item.find(':');
        if (colon == std::string::npos || item.find(':', colon + 1) != std::string::npos) {
            throw std::invalid_argument(
                ctx + ": expected <fem_id>:<type> or <start>-<end>:<type> in 'fems', got '" + item + "'");
        }
        const std::string id_part = trim(item.substr(0, colon));
        const std::uint64_t ftype64 = parse_strict_u64(ctx, "fems", trim(item.substr(colon + 1)));
        if (ftype64 == 0 || ftype64 > 0xffffull) {
            throw std::invalid_argument(ctx + ": out-of-range type in 'fems': '" + item + "'");
        }
        const auto ftype = static_cast<std::uint16_t>(ftype64);

        std::uint64_t start_id = 0;
        std::uint64_t end_id = 0;
        const auto dash = id_part.find('-');
        if (dash == std::string::npos) {
            start_id = end_id = parse_strict_u64(ctx, "fems", id_part);
        } else {
            if (id_part.find('-', dash + 1) != std::string::npos) {
                throw std::invalid_argument(ctx + ": invalid FEM range in 'fems': '" + item + "'");
            }
            start_id = parse_strict_u64(ctx, "fems", trim(id_part.substr(0, dash)));
            end_id = parse_strict_u64(ctx, "fems", trim(id_part.substr(dash + 1)));
            if (start_id > end_id || (end_id - start_id) > 256ull) {
                throw std::invalid_argument(ctx + ": invalid FEM range in 'fems': '" + item + "'");
            }
        }
        if (end_id > 0xffffffffull) {
            throw std::invalid_argument(ctx + ": out-of-range FEM ID in 'fems': '" + item + "'");
        }
        for (std::uint64_t fid64 = start_id; fid64 <= end_id; ++fid64) {
            const auto fid = static_cast<std::uint32_t>(fid64);
            if (!seen_ids.insert(fid).second) {
                throw std::invalid_argument(ctx + ": duplicate fem_id in 'fems': '" + item + "'");
            }
            if (!seen_geos.insert(fid & 0xffffu).second) {
                throw std::invalid_argument(ctx + ": duplicate 16-bit GEO in 'fems': '" + item + "'");
            }
            out.push_back(FemExpectation{fid, ftype});
        }
    }
    if (out.empty()) {
        throw std::invalid_argument(ctx + ": 'fems' list contains no valid <fem_id>:<type> entries");
    }
    return out;
}

inline FullHardwareTrigger parse_full_trigger(const std::string& ctx, const std::string& val) {
    const auto colon = val.find(':');
    if (colon == std::string::npos) {
        throw std::invalid_argument(ctx + ": expected <fem_id>:<channel> in 'full_trigger', got '" + val + "'");
    }
    const std::uint64_t fid64 = parse_strict_u64(ctx, "full_trigger", trim(val.substr(0, colon)));
    const std::uint64_t ch64 = parse_strict_u64(ctx, "full_trigger", trim(val.substr(colon + 1)));
    if (fid64 > 0xffffffffull || ch64 >= 256ull) {
        throw std::invalid_argument(ctx + ": out-of-range <fem_id>:<channel> in 'full_trigger': '" + val + "'");
    }
    return FullHardwareTrigger{static_cast<std::uint32_t>(fid64), static_cast<std::uint16_t>(ch64)};
}

inline void parse_calib_conf_single_pass(const std::filesystem::path& conf_path, ParsedCalibConf& dst) {
    std::ifstream in(conf_path);
    if (!in) throw std::runtime_error("cannot open calibration config file: " + conf_path.string());

    std::string current_sec;
    bool saw_vdc_offsets = false;
    std::string line;
    std::size_t lineno = 0;
    while (std::getline(in, line)) {
        ++lineno;
        const std::string t = trim(line);
        if (t.empty()) continue;

        const std::string ctx = conf_path.string() + ":" + std::to_string(lineno);
        if (t.front() == '[') {
            if (t.back() != ']') {
                throw std::invalid_argument(ctx + ": malformed section header '" + t + "'");
            }
            const std::string sec = trim(t.substr(1, t.size() - 2));
            if (sec == "artemis") {
                throw std::invalid_argument(
                    ctx + ": section '[artemis]' has been renamed to '[analysis]' (expected [detector], [analysis], or [hist])");
            }
            if (sec != "detector" && sec != "analysis" && sec != "hist") {
                throw std::invalid_argument(
                    ctx + ": unknown section '[" + sec + "]' (expected [detector], [analysis], or [hist])");
            }
            current_sec = sec;
            continue;
        }

        const auto eq = t.find('=');
        if (eq == std::string::npos) {
            throw std::invalid_argument(ctx + ": expected 'key = value', got '" + t + "'");
        }
        const std::string k = trim(t.substr(0, eq));
        const std::string v = trim(t.substr(eq + 1));
        if (k.empty()) {
            throw std::invalid_argument(ctx + ": empty key before '='");
        }
        if (current_sec.empty()) {
            throw std::invalid_argument(
                ctx + ": key '" + k + "' must appear inside a [detector], [analysis], or [hist] section");
        }

        if (const char* hint = retired_key_guidance(k)) {
            throw std::invalid_argument(ctx + ": retired key '" + k + "' (" + hint + ")");
        }
        const char* right_sec = expected_section_for_key(k);
        if (right_sec[0] == '\0') {
            throw std::invalid_argument(ctx + ": unknown key '" + k + "' in [" + current_sec + "]");
        }
        if (current_sec != right_sec) {
            throw std::invalid_argument(
                ctx + ": key '" + k + "' belongs in [" + right_sec + "], not [" + current_sec + "]");
        }

        if (current_sec == "detector") {
            if (k == "calib_dir") {
                if (!v.empty()) {
                    std::filesystem::path p(v);
                    dst.calib_dir = p.is_absolute() ? p : (conf_path.parent_path() / p);
                }
            } else if (k == "vdc_id_offsets") {
                if (saw_vdc_offsets) throw std::invalid_argument(ctx + ": duplicate vdc_id_offsets");
                dst.vdc_id_offsets = parse_vdc_offsets(ctx, v);
                saw_vdc_offsets = true;
            } else if (k == "xt_dir") {
                if (v.empty()) {
                    dst.xt_dir.clear();
                } else {
                    std::filesystem::path p(v);
                    dst.xt_dir = p.is_absolute() ? p : (conf_path.parent_path() / p);
                }
            } else if (k == "runs") {
                parse_runs_spec(ctx, v, dst);
            } else if (k == "fems") {
                if (v.empty()) dst.fems.clear();
                else dst.fems = parse_fems_spec(ctx, v);
            } else if (k == "hbf_order") {
                dst.hbf_order = parse_bool(ctx, k, v);
            } else if (k == "full_trigger") {
                dst.full_hbf = (v == "hbf");
                if (v.empty() || dst.full_hbf) dst.full_trigger.reset();
                else dst.full_trigger = parse_full_trigger(ctx, v);
            } else if (k == "trigger_window_4ns") {
                const auto [bef, aft] = parse_trigger_window(ctx, k, v);
                dst.trigger_before_4ns = bef;
                dst.trigger_after_4ns = aft;
            } else if (k == "pl_ref") {
                if (v != "ps1" && v != "ps2" && v != "ps3") {
                    throw std::invalid_argument(ctx + ": pl_ref must be ps1, ps2, or ps3");
                }
                dst.pl_ref_left_id = 2 * (v.back() - '1');
                dst.pl_ref_right_id = dst.pl_ref_left_id + 1;
            } else if (k == "pl_coincidence_ns") {
                dst.pl_coincidence_ns = parse_strict_double(ctx, k, v);
                if (dst.pl_coincidence_ns < 0.0) {
                    throw std::invalid_argument(ctx + ": 'pl_coincidence_ns' must be >= 0");
                }
            } else if (k == "vdc_dt_ns") {
                const HistAxis ax = parse_axis(ctx, k, v, 1500);
                if (ax.nbins < 10) {
                    throw std::invalid_argument(ctx + ": 'vdc_dt_ns' bin count must be >= 10");
                }
                dst.vdc_dt_min_ns = ax.min;
                dst.vdc_dt_max_ns = ax.max;
                dst.vdc_dt_nbins = ax.nbins;
            } else if (k == "bld_vdc_offset_ns") {
                dst.bld_vdc_offset_ns = parse_strict_double(ctx, k, v);
            } else if (k == "map") {
                dst.file_names.map = v;
            } else if (k == "vdc_tcal") {
                dst.file_names.vdc_tcal = v;
            } else if (k == "pla_str_tcal") {
                dst.file_names.pla_str_tcal = v;
            } else if (k == "pla_att_tcal") {
                dst.file_names.pla_att_tcal = v;
            } else if (k == "rf_tcal") {
                dst.file_names.rf_tcal = v;
            }
        } else if (current_sec == "analysis") {
            if (k == "rf") {
                dst.rf_enabled = parse_bool(ctx, k, v);
            } else if (k == "save_detail") {
                try {
                    dst.save_detail = parse_save_detail(v);
                } catch (const std::exception& e) {
                    throw std::invalid_argument(ctx + ": " + e.what());
                }
            } else if (k == "cluster_time_window_ns") {
                dst.cluster_time_window_ns = parse_strict_double(ctx, k, v);
                if (dst.cluster_time_window_ns <= 0.0) {
                    throw std::invalid_argument(ctx + ": 'cluster_time_window_ns' must be > 0");
                }
            } else if (k == "cluster_hits") {
                const auto [lo, hi] = parse_range_size(ctx, k, v);
                dst.cluster_min_hits = lo;
                dst.cluster_max_hits = hi;
            } else if (k == "cluster_min_wires") {
                const auto u = parse_strict_u64(ctx, k, v);
                if (u < 1) throw std::invalid_argument(ctx + ": 'cluster_min_wires' must be >= 1");
                dst.cluster_min_wires = static_cast<std::size_t>(u);
            } else if (k == "track_seed_window_ns") {
                dst.track_seed_window_ns = parse_strict_double(ctx, k, v);
                if (dst.track_seed_window_ns < 0.0) {
                    throw std::invalid_argument(ctx + ": 'track_seed_window_ns' must be >= 0");
                }
            } else if (k == "track_max_ssr") {
                dst.track_max_ssr = parse_strict_double(ctx, k, v);
                if (dst.track_max_ssr <= 0.0) {
                    throw std::invalid_argument(ctx + ": 'track_max_ssr' must be > 0");
                }
            } else if (k == "thx_gate_deg") {
                const auto [lo, hi] = parse_range_double(ctx, k, v);
                dst.thx_min_deg = lo;
                dst.thx_max_deg = hi;
            } else if (k == "y_proj_z_mm") {
                dst.y_proj_z_mm = parse_strict_double(ctx, k, v);
            } else if (k == "y_gate_mm") {
                const auto [lo, hi] = parse_range_double(ctx, k, v);
                dst.y_min_mm = lo;
                dst.y_max_mm = hi;
            } else if (k == "kev_per_mm") {
                dst.kev_per_mm = parse_strict_double(ctx, k, v);
                if (dst.kev_per_mm <= 0.0) {
                    throw std::invalid_argument(ctx + ": 'kev_per_mm' must be > 0");
                }
            } else if (k == "central_momentum_mev_c") {
                dst.central_momentum_mev_c = parse_strict_double(ctx, k, v);
                if (dst.central_momentum_mev_c < 0.0) {
                    throw std::invalid_argument(ctx + ": 'central_momentum_mev_c' must be >= 0");
                }
            } else if (k == "particle_mass_mev") {
                dst.particle_mass_mev = parse_strict_double(ctx, k, v);
                if (dst.particle_mass_mev < 0.0) {
                    throw std::invalid_argument(ctx + ": 'particle_mass_mev' must be >= 0");
                }
            } else if (k == "focal_dispersion_mm_per_pct") {
                dst.focal_dispersion_mm_per_pct = parse_strict_double(ctx, k, v);
                if (dst.focal_dispersion_mm_per_pct == 0.0) {
                    throw std::invalid_argument(
                        ctx + ": 'focal_dispersion_mm_per_pct' must be non-zero (signed value allowed)");
                }
            }
        } else if (current_sec == "hist") {
            if (k == "enabled") {
                dst.hist.enabled = parse_bool(ctx, k, v);
            } else if (k == "focal_x_mm") {
                dst.hist.focal_x_mm = parse_axis(ctx, k, v, 1200);
                dst.focal_x_explicit = true;
            } else if (k == "focal_x_2d_mm") {
                dst.hist.focal_x_2d_mm = parse_axis(ctx, k, v, 240);
                dst.focal_x_2d_explicit = true;
            } else if (k == "focal_y_mm") {
                dst.hist.focal_y_mm = parse_axis(ctx, k, v, 160);
            } else if (k == "focal_thx_deg") {
                dst.hist.focal_thx_deg = parse_axis(ctx, k, v, 200);
            } else if (k == "focal_thy_deg") {
                dst.hist.focal_thy_deg = parse_axis(ctx, k, v, 100);
            } else if (k == "vdc_raw_t_ns") {
                dst.hist.vdc_raw_t_ns = parse_axis(ctx, k, v, 200);
            } else if (k == "vdc_dt_2d_ns") {
                if (v.empty()) dst.hist.vdc_dt_2d_ns.reset();
                else dst.hist.vdc_dt_2d_ns = parse_axis(ctx, k, v, 200);
            } else if (k == "vdc_q") {
                dst.hist.vdc_q = parse_axis(ctx, k, v, 200);
            } else if (k == "pla_str_q") {
                dst.hist.pla_str_q = parse_axis(ctx, k, v, 200);
            } else if (k == "pla_att_q") {
                dst.hist.pla_att_q = parse_axis(ctx, k, v, 200);
            } else if (k == "pla_tdiff_ns") {
                dst.hist.pla_tdiff_ns = parse_axis(ctx, k, v, 200);
            } else if (k == "pla_qdiff") {
                dst.hist.pla_qdiff = parse_axis(ctx, k, v, 200);
            } else if (k == "rf_t_ns") {
                dst.hist.rf_t_ns = parse_axis(ctx, k, v, 200);
            }
        }
    }

    if (dst.focal_x_explicit && !dst.focal_x_2d_explicit) {
        dst.hist.focal_x_2d_mm.min = dst.hist.focal_x_mm.min;
        dst.hist.focal_x_2d_mm.max = dst.hist.focal_x_mm.max;
        dst.hist.focal_x_2d_mm.nbins = std::min<std::size_t>(dst.hist.focal_x_mm.nbins, 240);
    }
}

inline void apply_parsed_calib_conf(const ParsedCalibConf& cfg, CalibConfig& out) {
    auto& calib = out.calib;
    if (cfg.runs_specified) {
        calib.allow_any_run = false;
        calib.applicable_runs = cfg.applicable_runs;
        if (cfg.applicable_runs.size() == 1 &&
            cfg.applicable_runs[0].first == cfg.applicable_runs[0].last) {
            calib.expected_run = cfg.applicable_runs[0].first;
        } else {
            calib.expected_run.reset();
        }
    } else {
        calib.allow_any_run = true;
        calib.applicable_runs.clear();
        calib.expected_run.reset();
    }

    calib.full_hw_trigger = cfg.full_trigger;
    calib.hbf_order = cfg.hbf_order;
    calib.full_hbf = cfg.full_hbf;
    calib.slicer_before_ticks = cfg.trigger_before_4ns;
    calib.slicer_after_ticks = cfg.trigger_after_4ns;
    calib.pl_ref_left_id = cfg.pl_ref_left_id;
    calib.pl_ref_right_id = cfg.pl_ref_right_id;
    calib.pl_coincidence_ns = cfg.pl_coincidence_ns;
    calib.vdc_dt_min_ns = cfg.vdc_dt_min_ns;
    calib.vdc_dt_max_ns = cfg.vdc_dt_max_ns;
    calib.vdc_dt_nbins = cfg.vdc_dt_nbins;
    calib.bld_vdc_offset_ns = cfg.bld_vdc_offset_ns;
    calib.rf_enabled = cfg.rf_enabled;

    calib.kinematics = KinematicsConfig{
        cfg.focal_dispersion_mm_per_pct,
        cfg.central_momentum_mev_c,
        cfg.particle_mass_mev};

    if (!cfg.xt_dir.empty()) {
        calib = apply_xt_dir_to_calib(calib, cfg.xt_dir);
    }

    auto& popts = out.pipeline_opts;
    popts.save_detail = cfg.save_detail;
    popts.cluster_time_window_ns = cfg.cluster_time_window_ns;
    popts.cluster_min_hits = cfg.cluster_min_hits;
    popts.cluster_max_hits = cfg.cluster_max_hits;
    popts.cluster_min_wires = cfg.cluster_min_wires;
    popts.track_seed_window_ns = cfg.track_seed_window_ns;
    popts.track_max_ssr = cfg.track_max_ssr;
    popts.thx_min_deg = cfg.thx_min_deg;
    popts.thx_max_deg = cfg.thx_max_deg;
    popts.y_proj_z_mm = cfg.y_proj_z_mm;
    popts.y_min_mm = cfg.y_min_mm;
    popts.y_max_mm = cfg.y_max_mm;
    popts.kev_per_mm = cfg.kev_per_mm;
    popts.hist = cfg.hist;
    validate_pipeline_dependencies(popts);
}

inline std::string trim_ws(const std::string& s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

} // namespace detail::calib

GR_DETAIL_DEF bool AcquisitionMetadata::differs_from(const DetectorCalib& c) const noexcept {
    return known && (hbf_order != c.hbf_order || full_hbf != c.full_hbf ||
                     before != static_cast<unsigned>(c.slicer_before_ticks) ||
                     after != static_cast<unsigned>(c.slicer_after_ticks) ||
                     trigger.has_value() != c.full_hw_trigger.has_value() ||
                     (trigger && (trigger->fem_id != c.full_hw_trigger->fem_id ||
                                  trigger->channel != c.full_hw_trigger->channel)));
}

GR_DETAIL_DEF std::string AcquisitionMetadata::json() const {
    std::ostringstream s;
    s << std::boolalpha << "{\"known\":" << known
      << ",\"origin\":\"" << (tap ? "grraw" : known ? "dat" : "unknown")
      << "\",\"coverage\":\"" << (selected_hbf ? "selected_hbf" : gaps ? "gaps" :
            sampled ? "sampled" : tap || !known ? "unknown" : "input_file")
      << "\",\"sampled\":" << sampled << ",\"sequenced\":" << sequenced
      << ",\"hbf_order\":" << hbf_order << ",\"full_hbf\":" << full_hbf
      << ",\"sequence_gaps\":" << gaps;
    if (selected_hbf) s << ",\"selected_hbf\":" << *selected_hbf;
    if (known) {
        s << ",\"trigger_window_4ns\":[-" << before << ',' << after << "],\"full_trigger\":";
        if (trigger) s << '[' << trigger->fem_id << ',' << trigger->channel << ']';
        else s << "null";
    }
    return s.str() + "}";
}

GR_DETAIL_DEF void validate_pipeline_dependencies(const PipelineOptions& opts) {
    if (opts.enable_time_calibration && !opts.enable_mapping) {
        throw std::invalid_argument("enable_time_calibration requires enable_mapping");
    }
    if (opts.enable_drift_calibration && !opts.enable_time_calibration) {
        throw std::invalid_argument("enable_drift_calibration requires enable_time_calibration");
    }
    if (opts.enable_clustering && !opts.enable_drift_calibration) {
        throw std::invalid_argument("enable_clustering requires enable_drift_calibration");
    }
    if (opts.enable_tracking && !opts.enable_clustering) {
        throw std::invalid_argument("enable_tracking requires enable_clustering");
    }
    if (opts.enable_spectrum && !opts.enable_tracking) {
        throw std::invalid_argument("enable_spectrum requires enable_tracking");
    }
    if (!(opts.thx_min_deg < opts.thx_max_deg)) {
        throw std::invalid_argument("thx_min_deg must be less than thx_max_deg");
    }
    if (!(opts.y_min_mm < opts.y_max_mm)) {
        throw std::invalid_argument("y_min_mm must be less than y_max_mm");
    }
    if (opts.cluster_min_hits < 1 || opts.cluster_min_hits > opts.cluster_max_hits) {
        throw std::invalid_argument("cluster_min_hits must satisfy 1 <= min <= max");
    }
    if (opts.cluster_min_wires < 1) {
        throw std::invalid_argument("cluster_min_wires must be >= 1");
    }
    if (!(opts.track_max_ssr > 0.0) || !std::isfinite(opts.track_max_ssr)) {
        throw std::invalid_argument("track_max_ssr must be finite and > 0");
    }
}

GR_DETAIL_DEF GrGeometry build_gr_geometry_from_yaml(const std::filesystem::path& geometry_yaml,
                                                     const std::filesystem::path& plane_yaml) {
    std::ifstream g_in(geometry_yaml);
    detail::calib::require(bool(g_in), "cannot open geometry YAML: " + geometry_yaml.string());

    std::array<double, 3> chamber_pos{{0.0, 0.0, 0.0}};
    double chamber_angle = 0.0;
    bool turned = false;
    std::set<std::string> seen_geom_keys;

    std::string line;
    while (std::getline(g_in, line)) {
        const std::string t = detail::calib::trim(line);
        if (t.empty()) continue;
        const auto colon = t.find(':');
        detail::calib::require(colon != std::string::npos, "invalid line in geometry.yaml: " + t);
        const std::string key = detail::calib::trim(t.substr(0, colon));
        std::string val = detail::calib::trim(t.substr(colon + 1));
        detail::calib::require(seen_geom_keys.insert(key).second,
                               "duplicate key in geometry.yaml: " + key);
        if (key == "position") {
            std::replace(val.begin(), val.end(), '[', ' ');
            std::replace(val.begin(), val.end(), ']', ' ');
            std::replace(val.begin(), val.end(), ',', ' ');
            std::istringstream ss(val);
            std::string tok0, tok1, tok2;
            detail::calib::require(bool(ss >> tok0 >> tok1 >> tok2) && (ss >> std::ws).eof(),
                                   "invalid position vector in geometry.yaml");
            chamber_pos[0] = detail::calib::parse_strict_double("geometry.yaml", "position[0]", tok0);
            chamber_pos[1] = detail::calib::parse_strict_double("geometry.yaml", "position[1]", tok1);
            chamber_pos[2] = detail::calib::parse_strict_double("geometry.yaml", "position[2]", tok2);
        } else if (key == "angle") {
            chamber_angle = detail::calib::parse_strict_double("geometry.yaml", "angle", val);
        } else if (key == "turned") {
            const int turned_val = detail::calib::parse_strict_int("geometry.yaml", "turned", val);
            detail::calib::require(turned_val == 0 || turned_val == 1,
                                   "turned must be 0 or 1 in geometry.yaml");
            turned = (turned_val != 0);
        } else if (key == "plane_config") {
            if (val.size() >= 2 &&
                ((val.front() == '"' && val.back() == '"') ||
                 (val.front() == '\'' && val.back() == '\''))) {
                val = detail::calib::trim_ws(val.substr(1, val.size() - 2));
            }
            detail::calib::require(!val.empty(), "plane_config in geometry.yaml must be a non-empty string");
        } else {
            detail::calib::require(false, "unknown key in geometry.yaml: " + key);
        }
    }
    detail::calib::require(!g_in.bad(), "I/O error reading geometry YAML: " + geometry_yaml.string());

    static constexpr std::array<const char*, 4> kOrder{{"x1", "u1", "x2", "u2"}};
    auto plane_index = [](const std::string& name) -> int {
        for (int i = 0; i < 4; ++i) {
            if (name == kOrder[static_cast<std::size_t>(i)]) return i;
        }
        return -1;
    };

    std::ifstream p_in(plane_yaml);
    detail::calib::require(bool(p_in), "cannot open plane YAML: " + plane_yaml.string());
    std::array<detail::calib::RawPlaneYaml, 4> by_idx{};
    std::array<bool, 4> seen_plane{};
    std::set<std::string> seen_plane_names;
    int current_idx = -1;
    std::string current_plane;
    while (std::getline(p_in, line)) {
        const std::string t = detail::calib::trim(line);
        if (t.empty()) continue;
        if (t[0] == '-') {
            std::string rest = detail::calib::trim(t.substr(1));
            const auto colon = rest.find(':');
            detail::calib::require(colon != std::string::npos, "expected plane header in plane.yaml: " + t);
            current_plane = detail::calib::trim(rest.substr(0, colon));
            detail::calib::require(seen_plane_names.insert(current_plane).second,
                                   "duplicate plane in plane.yaml: " + current_plane);
            current_idx = plane_index(current_plane);
            detail::calib::require(current_idx >= 0,
                                   "unknown plane in plane.yaml: " + current_plane);
            seen_plane[static_cast<std::size_t>(current_idx)] = true;
            by_idx[static_cast<std::size_t>(current_idx)].present = true;
            continue;
        }
        detail::calib::require(current_idx >= 0, "property before plane name in plane.yaml");
        const auto colon = t.find(':');
        detail::calib::require(colon != std::string::npos, "invalid property in plane.yaml: " + t);
        const std::string key = detail::calib::trim(t.substr(0, colon));
        const std::string val = detail::calib::trim(t.substr(colon + 1));
        auto& dst = by_idx[static_cast<std::size_t>(current_idx)];
        if (key == "z") {
            detail::calib::require(!dst.has_z, "duplicate key 'z' in plane.yaml for " + current_plane);
            dst.z = detail::calib::parse_strict_double("plane.yaml:" + current_plane, key, val);
            dst.has_z = true;
        } else if (key == "nWire") {
            detail::calib::require(!dst.has_nwire, "duplicate key 'nWire' in plane.yaml for " + current_plane);
            dst.nwire = detail::calib::parse_strict_int("plane.yaml:" + current_plane, key, val);
            dst.has_nwire = true;
        } else if (key == "cellSize") {
            detail::calib::require(!dst.has_cell_size, "duplicate key 'cellSize' in plane.yaml for " + current_plane);
            dst.cell_size = detail::calib::parse_strict_double("plane.yaml:" + current_plane, key, val);
            dst.has_cell_size = true;
        } else if (key == "angle") {
            detail::calib::require(!dst.has_angle, "duplicate key 'angle' in plane.yaml for " + current_plane);
            dst.angle = detail::calib::parse_strict_double("plane.yaml:" + current_plane, key, val);
            dst.has_angle = true;
        } else if (key == "center") {
            detail::calib::require(!dst.has_center, "duplicate key 'center' in plane.yaml for " + current_plane);
            dst.center = detail::calib::parse_strict_double("plane.yaml:" + current_plane, key, val);
            dst.has_center = true;
        } else {
            detail::calib::require(false, "unknown key '" + key + "' in plane.yaml for " + current_plane);
        }
    }
    detail::calib::require(!p_in.bad(), "I/O error reading plane YAML: " + plane_yaml.string());

    GrGeometry geom{};
    detail::calib::require(std::isfinite(geom.beam_tilt_deg), "non-finite beam_tilt_deg in GR geometry");
    std::array<std::array<double, 4>, 4> h_mat{};
    for (std::size_t i = 0; i < 4; ++i) {
        const auto& src = by_idx[i];
        detail::calib::require(seen_plane[i] && src.present,
                               std::string("missing plane in plane.yaml: ") + kOrder[i]);
        detail::calib::require(src.has_z && src.has_nwire && src.has_cell_size && src.has_angle && src.has_center,
                               std::string("missing required key in plane.yaml for plane: ") + kOrder[i]);
        detail::calib::require(src.cell_size > 0.0,
                               std::string("cellSize must be > 0 in plane.yaml for plane: ") + kOrder[i]);
        detail::calib::require(src.nwire >= 1 && src.nwire <= 512,
                               std::string("nWire must be in 1..512 in plane.yaml for plane: ") + kOrder[i]);
        double deg = chamber_angle + src.angle;
        if (turned) deg = 180.0 - deg;
        const double rad = deg * (detail::calib::kPi / 180.0);
        const double c = std::cos(rad);
        const double s = std::sin(rad);
        const double z = chamber_pos[2] + (turned ? -src.z : src.z);
        const double offset = chamber_pos[0] * c + chamber_pos[1] * s;
        // Convert 1-based Artemis plane.yaml `center` to 0-based `center_wire`.
        const double center_wire_0based = src.center - 1.0;
        detail::calib::require(std::isfinite(deg) && std::isfinite(c) && std::isfinite(s) &&
                                   std::isfinite(z) && std::isfinite(offset) && std::isfinite(center_wire_0based),
                               std::string("non-finite geometry computed for plane: ") + kOrder[i]);
        geom.planes[i] = PlaneGeometry{
            kOrder[i], src.nwire, center_wire_0based, src.cell_size, offset, z, c, s};
        h_mat[i] = {{c, s, z * c, z * s}};
    }
    geom.inv_matrix = detail::calib::invert_4x4(h_mat);
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
            detail::calib::require(std::isfinite(geom.inv_matrix[i][j]),
                                   "non-finite entry in inverted four-plane GR geometry matrix");
        }
    }
    const double tilt_rad = geom.beam_tilt_deg * detail_math::kDegToRad;
    geom.beam_tilt_sin = std::sin(tilt_rad);
    geom.beam_tilt_cos = std::cos(tilt_rad);
    geom.cached_beam_tilt_deg = geom.beam_tilt_deg;
    geom.valid = true;
    return geom;
}

namespace detail::calib {
inline DetectorCalib load_detector_dir(
    const std::filesystem::path& dir,
    std::optional<std::uint64_t> expected_run_override,
    const std::vector<FemExpectation>& custom_fems,
    const CalibFileNames& file_names,
    bool rf_enabled,
    const std::optional<std::array<int, 4>>& offsets) {
    if (!offsets) {
        throw std::invalid_argument(dir.string() +
            ": missing required [detector] vdc_id_offsets (X1,U1,X2,U2) in calibration config");
    }
    DetectorCalib calib;
    calib.plane_wire_starts = *offsets;
    if (!dir.filename().empty()) {
        calib.calib_id = dir.filename().string();
    }
    calib.expected_run = expected_run_override;
    if (expected_run_override) {
        calib.allow_any_run = false;
        calib.applicable_runs = {RunRange{*expected_run_override, *expected_run_override}};
    } else {
        calib.allow_any_run = true;
        calib.applicable_runs.clear();
    }

    if (!custom_fems.empty()) {
        calib.expected_fems = custom_fems;
        for (std::size_t idx = 0; idx < calib.expected_fems.size(); ++idx) {
            const auto& fem = calib.expected_fems[idx];
            detail::calib::require(calib.fem_id_to_slot.emplace(fem.fem_id, idx).second,
                                   "duplicate fem_id in fems configuration");
            detail::calib::require(calib.geo_to_slot.emplace(fem.fem_id & 0xffffu, idx).second,
                                   "duplicate 16-bit GEO in fems configuration");
        }
    } else {
        // Default 10 GR AMANEQ FEMs: 0xc0a802a0..a8 (LR type 6), 0xc0a802a9 (HR type 5)
        for (unsigned idx = 0; idx < 10; ++idx) {
            const std::uint32_t fem_id = 0xc0a802a0u + idx;
            const std::uint16_t fem_type = (idx == 9) ? 5u : 6u;
            calib.expected_fems.push_back({fem_id, fem_type});
            calib.fem_id_to_slot[fem_id] = idx;
            calib.geo_to_slot[fem_id & 0xffffu] = idx;
        }
    }
    calib.fem_channels.assign(calib.expected_fems.size(), {});
    calib.rebuild_lookup_tables();

    calib.rf_enabled = rf_enabled;
    const auto map_path = dir / (file_names.map.empty() ? "gr.map" : file_names.map);
    const auto ids = detail::calib::read_wiring(calib, map_path);
    calib.file_sha256["gr.map"] = sha256_file_hex(map_path);

    struct TcalSpec {
        const std::string& explicit_name;
        const char* primary_name;
        const char* legacy_fallback;
    };
    const std::array<TcalSpec, 4> tcal_specs{{
        {file_names.pla_str_tcal, "pla_str_tcal.dat", "pla_gr_str_ch2ns.dat"},
        {file_names.pla_att_tcal, "pla_att_tcal.dat", "pla_gr_att_ch2ns.dat"},
        {file_names.vdc_tcal, "vdc_tcal.dat", "vdc_gr_str.ch2ns.dat"},
        {file_names.rf_tcal, "rf_tcal.dat", "ch2ns.dat"},
    }};
    for (int g = 0; g < 4; ++g) {
        std::string label;
        const std::filesystem::path cpath = detail::calib::resolve_calib_file_path(
            dir, tcal_specs[g].explicit_name, tcal_specs[g].primary_name, tcal_specs[g].legacy_fallback, label);
        if (ids[static_cast<std::size_t>(g)].empty()) {
            calib.max_logical_id_by_group[static_cast<std::size_t>(g)] = -1;
            continue;
        }
        calib.max_logical_id_by_group[static_cast<std::size_t>(g)] = *ids[static_cast<std::size_t>(g)].rbegin();
        calib.file_sha256[tcal_specs[g].primary_name] = sha256_file_hex(cpath);
        std::ifstream in(cpath);
        detail::calib::require(bool(in), "cannot open time calibration file: " + label);
        AffineCalib a{};
        while (in >> a.intercept) {
            detail::calib::require(bool(in >> a.slope) && std::isfinite(a.slope) && std::isfinite(a.intercept),
                                   "invalid entry in time calibration file: " + label);
            calib.affine_calib[static_cast<std::size_t>(g)].push_back(a);
        }
        detail::calib::require(
            in.eof() &&
                static_cast<int>(calib.affine_calib[static_cast<std::size_t>(g)].size()) >
                    calib.max_logical_id_by_group[static_cast<std::size_t>(g)],
            "incomplete time calibration file: " + label);
    }

    static constexpr std::array<const char*, 4> kPlanes{{"x1", "u1", "x2", "u2"}};
    for (std::size_t p = 0; p < 4; ++p) {
        auto& table = calib.drift_tables[p];
        const std::filesystem::path pfile = dir / (std::string(kPlanes[p]) + ".dat");
        calib.drift_table_paths[p] = pfile;
        calib.file_sha256[pfile.filename().string()] = sha256_file_hex(pfile);
        std::ifstream in(pfile);
        detail::calib::require(bool(in), "cannot open drift table: " + pfile.string());
        int n = 0;
        detail::calib::require(bool(in >> n) && n >= 2, "invalid drift table knot count in " + pfile.string());
        const std::size_t init_cap = std::min<std::size_t>(static_cast<std::size_t>(n), 65536u);
        table.time_ns.reserve(init_cap);
        table.length_cm.reserve(init_cap);
        for (int i = 0; i < n; ++i) {
            double x = 0.0, y = 0.0;
            detail::calib::require(bool(in >> x >> y) && std::isfinite(x) && std::isfinite(y) &&
                                       (i == 0 || table.time_ns.back() < x),
                                   "non-monotonic or invalid drift knot in " + pfile.string());
            table.time_ns.push_back(x);
            table.length_cm.push_back(y);
        }
        table.index_grid();
        detail::calib::require((in >> std::ws).eof(), "trailing entries in drift table: " + pfile.string());
    }

    const std::filesystem::path geom_path = dir / "geometry.yaml";
    const std::filesystem::path plane_path = dir / "plane.yaml";
    const bool has_geom = std::filesystem::exists(geom_path);
    const bool has_plane = std::filesystem::exists(plane_path);
    detail::calib::require(has_geom == has_plane,
                           "incomplete GR geometry configuration in " + dir.string() +
                               ": both geometry.yaml and plane.yaml must be present (or neither)");
    if (has_geom && has_plane) {
        calib.file_sha256["geometry.yaml"] = sha256_file_hex(geom_path);
        calib.file_sha256["plane.yaml"] = sha256_file_hex(plane_path);
        calib.geometry = build_gr_geometry_from_yaml(geom_path, plane_path);
    }
    return calib;
}
} // namespace detail::calib

GR_DETAIL_DEF DetectorCalib DetectorCalib::load_dir(
    const std::filesystem::path& dir,
    std::optional<std::uint64_t> expected_run_override,
    const std::vector<FemExpectation>& custom_fems,
    const CalibFileNames& file_names,
    bool rf_enabled) {
    detail::calib::ParsedCalibConf parsed{};
    const auto conf = dir / "calib.conf";
    if (std::filesystem::exists(conf)) detail::calib::parse_calib_conf_single_pass(conf, parsed);
    auto calib = detail::calib::load_detector_dir(
        dir, expected_run_override, custom_fems, file_names, rf_enabled, parsed.vdc_id_offsets);
    calib.file_sha256["calib.conf"] = sha256_file_hex(conf);
    return calib;
}

GR_DETAIL_DEF std::string DetectorCalib::applicable_runs_string() const {
    if (allow_any_run) return "*";
    std::ostringstream os;
    for (std::size_t i = 0; i < applicable_runs.size(); ++i) {
        if (i) os << ',';
        if (applicable_runs[i].first == applicable_runs[i].last) {
            os << applicable_runs[i].first;
        } else {
            os << applicable_runs[i].first << '-' << applicable_runs[i].last;
        }
    }
    return os.str();
}

GR_DETAIL_DEF DetectorCalib apply_xt_dir_to_calib(const DetectorCalib& base,
                                                 const std::filesystem::path& xt_dir) {
    DetectorCalib updated = base;
    static constexpr const char* kPlanes[4] = {"x1", "u1", "x2", "u2"};
    for (std::size_t p = 0; p < 4; ++p) {
        const std::filesystem::path fpath = xt_dir / (std::string(kPlanes[p]) + ".dat");
        updated.drift_table_paths[p] = fpath;
        updated.file_sha256[fpath.filename().string()] = sha256_file_hex(fpath);
        std::ifstream in(fpath);
        detail::calib::require(bool(in), "cannot open X-t drift table: " + fpath.string());
        int n = 0;
        detail::calib::require(bool(in >> n) && n >= 2, "invalid knot count in X-t drift table");
        DriftTable tbl{};
        const std::size_t init_cap = std::min<std::size_t>(static_cast<std::size_t>(n), 65536u);
        tbl.time_ns.reserve(init_cap);
        tbl.length_cm.reserve(init_cap);
        for (int i = 0; i < n; ++i) {
            double x = 0.0, y = 0.0;
            detail::calib::require(bool(in >> x >> y) && std::isfinite(x) && std::isfinite(y) &&
                                       (i == 0 || tbl.time_ns.back() < x),
                                   "invalid or non-monotonic X knot in X-t drift table");
            tbl.time_ns.push_back(x);
            tbl.length_cm.push_back(y);
        }
        tbl.index_grid();
        detail::calib::require((in >> std::ws).eof(), "trailing entries in X-t drift table: " + fpath.string());
        updated.drift_tables[p] = std::move(tbl);
    }
    updated.calib_id = base.calib_id + "+xt(" + xt_dir.filename().string() + ")";
    return updated;
}

GR_DETAIL_DEF CalibConfig load_calib(const std::filesystem::path& calib_path) {
    if (!std::filesystem::exists(calib_path)) {
        throw std::runtime_error("calibration path does not exist: " + calib_path.string());
    }

    CalibConfig out{};
    if (std::filesystem::is_directory(calib_path)) {
        detail::calib::ParsedCalibConf parsed{};
        const std::filesystem::path auto_conf = calib_path / "calib.conf";
        if (std::filesystem::exists(auto_conf)) {
            detail::calib::parse_calib_conf_single_pass(auto_conf, parsed);
        }
        const std::filesystem::path base_dir = parsed.calib_dir.empty() ? calib_path : parsed.calib_dir;
        out.calib = detail::calib::load_detector_dir(
            base_dir, std::nullopt, parsed.fems, parsed.file_names, parsed.rf_enabled, parsed.vdc_id_offsets);
        detail::calib::apply_parsed_calib_conf(parsed, out);
        if (std::filesystem::exists(auto_conf)) {
            out.calib.file_sha256["calib.conf"] = sha256_file_hex(auto_conf);
        }
        return out;
    }

    detail::calib::ParsedCalibConf file_cfg{};
    detail::calib::parse_calib_conf_single_pass(calib_path, file_cfg);

    std::filesystem::path base_dir = file_cfg.calib_dir;
    const std::filesystem::path parent = calib_path.parent_path();
    const std::string map_name = file_cfg.file_names.map.empty() ? "gr.map" : file_cfg.file_names.map;
    if (base_dir.empty() && std::filesystem::exists((parent.empty() ? std::filesystem::path(".") : parent) / map_name)) {
        base_dir = parent.empty() ? std::filesystem::path(".") : parent;
    }
    if (base_dir.empty()) {
        throw std::invalid_argument(
            "standalone calib.conf '" + calib_path.string() + "' must specify 'calib_dir' under [detector]");
    }

    detail::calib::ParsedCalibConf merged{};
    const std::filesystem::path dir_conf = base_dir / "calib.conf";
    bool merged_base_conf = false;
    if (std::filesystem::exists(dir_conf)) {
        std::error_code ec;
        const bool same = std::filesystem::equivalent(dir_conf, calib_path, ec);
        if (!ec && !same) {
            detail::calib::parse_calib_conf_single_pass(dir_conf, merged);
            detail::calib::parse_calib_conf_single_pass(calib_path, merged);
            merged_base_conf = true;
        } else {
            merged = std::move(file_cfg);
        }
    } else {
        merged = std::move(file_cfg);
    }

    out.calib = detail::calib::load_detector_dir(
        base_dir, std::nullopt, merged.fems, merged.file_names, merged.rf_enabled, merged.vdc_id_offsets);
    out.calib.calib_id = calib_path.stem().string();
    detail::calib::apply_parsed_calib_conf(merged, out);
    if (merged_base_conf) {
        out.calib.file_sha256["base_calib.conf"] = sha256_file_hex(dir_conf);
    }
    out.calib.file_sha256["calib.conf"] = sha256_file_hex(calib_path);
    return out;
}

GR_DETAIL_DEF std::filesystem::path user_calib_config_file() {
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) {
        return std::filesystem::path(xdg) / "gr-decode" / "calib";
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return std::filesystem::path(home) / ".config" / "gr-decode" / "calib";
    }
    return {};
}

GR_DETAIL_DEF std::optional<std::filesystem::path> read_user_default_calib() {
    const std::filesystem::path cfg = user_calib_config_file();
    if (cfg.empty()) return std::nullopt;
    std::error_code ec;
    if (!std::filesystem::exists(cfg, ec) || !std::filesystem::is_regular_file(cfg, ec)) {
        return std::nullopt;
    }
    std::ifstream in(cfg);
    if (!in) return std::nullopt;
    std::string line;
    while (std::getline(in, line)) {
        line = detail::calib::trim_ws(line);
        if (!line.empty()) return std::filesystem::path(line);
    }
    return std::nullopt;
}

GR_DETAIL_DEF ResolvedCalibPath resolve_calib_path(const std::filesystem::path& cli_path) {
    if (!cli_path.empty()) {
        return {cli_path, CalibSource::Cli};
    }
    if (const char* env = std::getenv("GR_CALIB"); env != nullptr) {
        const std::string s = detail::calib::trim_ws(env);
        if (!s.empty()) {
            return {std::filesystem::path(s), CalibSource::Env};
        }
    }
    {
        std::error_code ec;
        const std::filesystem::path cwd_conf("calib.conf");
        if (std::filesystem::exists(cwd_conf, ec) && std::filesystem::is_regular_file(cwd_conf, ec)) {
            return {cwd_conf, CalibSource::Cwd};
        }
    }
    if (auto saved = read_user_default_calib()) {
        return {*saved, CalibSource::UserConfig};
    }
    if (const char* datadir = std::getenv("GR_DECODE_DATADIR"); datadir != nullptr) {
        const std::string s = detail::calib::trim_ws(datadir);
        if (!s.empty()) {
            std::error_code ec;
            const std::filesystem::path bundled = std::filesystem::path(s) / "calib" / "e616";
            if (std::filesystem::is_regular_file(bundled / "calib.conf", ec)) {
                return {bundled, CalibSource::Bundled};
            }
        }
    }
    return {};
}

} // namespace gr
