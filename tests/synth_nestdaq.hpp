#pragma once

#include "gr/calib.hpp"
#include "gr/span.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gr::synth {

// Low-level NestDAQ record & AMANEQ word packers
std::uint64_t pack_amaneq_word(std::uint8_t tag, std::uint16_t fem_type,
                               std::uint32_t channel, std::uint32_t tdc,
                               std::uint32_t tot = 0);

std::pair<std::uint64_t, std::uint64_t> pack_amaneq_delimiters(
    std::uint32_t heartbeat_24bit, std::uint16_t flags = 0, std::uint64_t second_low = 0);

std::vector<std::uint8_t> make_filesnk_v1(std::uint64_t run, std::uint16_t header_len = 304);
std::vector<std::uint8_t> make_filetrl_v1(std::uint64_t run, std::uint16_t header_len = 304);
std::vector<std::uint8_t> make_hbf_v1(Span<const std::uint64_t> words);
std::vector<std::uint8_t> make_stf_v1(std::uint32_t tf_id, std::uint32_t fem_type,
                                      std::uint32_t fem_id, ByteSpan children,
                                      std::uint16_t flags = 0);
std::vector<std::uint8_t> make_trgtime_v1(
    Span<const std::pair<std::uint32_t, std::uint32_t>> triggers);
std::vector<std::uint8_t> make_fltlogi_v1(std::uint32_t tf_id,
                                          std::uint32_t declared_triggers,
                                          ByteSpan children);
std::vector<std::uint8_t> make_timefrm_v1(std::uint32_t tf_id,
                                          std::uint32_t expected_sources,
                                          std::uint16_t tf_type,
                                          ByteSpan children);
std::vector<std::uint8_t> make_custom_record(std::string_view magic8,
                                             std::uint16_t flags,
                                             ByteSpan extra_header,
                                             ByteSpan payload);

void append_bytes(std::vector<std::uint8_t>& dst, ByteSpan src);

// Pre-built edge-case streams covering multi-HBF wrap, trailing words, overlapping windows, etc.
std::vector<std::uint8_t> build_multi_hbf_wrap_full_stream(std::uint64_t run = 9001);
std::vector<std::uint8_t> build_meta_slice_edge_stream(std::uint64_t run = 9002);

// Synthetic GR calibration directory generator (100% self-contained, 0-based gr.map)
struct SynthCalibOptions {
    std::string runs{"*"};
    double focal_dispersion_mm_per_pct{218.51};
    double central_momentum_mev_c{1000.0};
    double particle_mass_mev{938.272};
    double bld_vdc_offset_ns{0.0};
    std::string save_detail{"summary"};
    std::string thx_gate_deg{"-10.0:10.0"};
    std::string y_gate_mm{"-40.0:40.0"};
    double y_proj_z_mm{0.0};
    double kev_per_mm{34.6};
    bool rf_enabled{true};
    bool hist_enabled{true};
    double plane_angle_offset_deg{0.0};
    double vdc_drift_slope_mm_per_wire{3.5};
};

struct SynthCalibPaths {
    std::filesystem::path dir{};
    std::filesystem::path conf{};
};

SynthCalibPaths create_synth_calib_dir(const std::filesystem::path& dir,
                                       const SynthCalibOptions& opts = {});

// Synthetic physics event specification for generating valid 4-plane VDC tracks + plastics + RF
struct SynthPhysicsEvent {
    double x_fp_mm{0.0};
    double y_fp_mm{0.0};
    double thx_deg{0.0};
    double thy_deg{0.0};
    bool emit_vdc{true};
    bool emit_pl_ref{true};
    bool emit_double_pl_ref{false}; // pileup test: reference_count == 2
    bool emit_ps1_str{true};
    bool emit_ps3_str{true};
    bool emit_ps_att{true};
    double ps_tdiff_ns{2.0};
    double ps_tot_l_ns{40.0};
    double ps_tot_r_ns{90.0};
    std::vector<double> rf_offsets_ns{}; // relative to t_ref_ns
    double vdc_extra_dt_ns{0.0};
    std::uint32_t hbf_id{100};
    std::uint32_t trigger_tick_4ns{500}; // t_ref_ns = 2000.0 ns
};

struct SynthRunSpec {
    std::uint64_t run{9100};
    bool full_mode{false};
    std::vector<SynthPhysicsEvent> events;
};

// Build a NestDAQ FileSink (.dat) stream matching the synthetic calibration directory.
std::vector<std::uint8_t> build_synth_physics_dat(const SynthRunSpec& spec,
                                                  const gr::DetectorCalib& calib,
                                                  double drift_slope_mm_per_wire = 3.5);

// Helper to generate N deterministic synthetic physics events centered on a Gaussian peak
// with optional horizontal angular aberration: x_meas = x_true - c1_true*thx - c2_true*thx^2.
std::vector<SynthPhysicsEvent> make_synth_peak_events(std::size_t n_events,
                                                      double mean_x_mm = 10.0,
                                                      double sigma_x_mm = 1.5,
                                                      double c1_aberr_mm_per_deg = 0.0,
                                                      double c2_aberr_mm_per_deg2 = 0.0,
                                                      std::uint32_t seed = 42,
                                                      bool include_pileup_and_missing_ref = false);

// Helper: write bytes to a file (creating parent directories).
void write_file_bytes(const std::filesystem::path& path, ByteSpan data);

// Helper: compute SHA-256 hex digest of a file (wraps gr::sha256_file_hex).
std::string file_sha256_hex(const std::filesystem::path& path);

} // namespace gr::synth
