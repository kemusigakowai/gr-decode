#include "synth_nestdaq.hpp"

#include "gr/detail/sha256.hpp"
#include "gr/endian.hpp"
#include "gr/event.hpp"

#include <cmath>
#include <fstream>
#include <iomanip>
#include <random>
#include <stdexcept>

namespace gr::synth {

namespace fs = std::filesystem;

namespace {

// Linear X-t table matching create_synth_calib_dir():
//   dt in [-250.0, +50.0] ns -> drift in [0.0, 10.0] mm (0.0 .. 1.0 cm)
constexpr double kXtTMin = -250.0;
constexpr double kXtTMax = 50.0;
constexpr double kXtMaxDriftMm = 10.0;

double drift_mm_to_dt_ns(double drift_mm) {
    const double d = std::max(0.0, std::min(kXtMaxDriftMm, drift_mm));
    return kXtTMin + (d / kXtMaxDriftMm) * (kXtTMax - kXtTMin);
}

// Convert exact ns (using slope = 1.0 for type 6 LR, 1/1024 for type 5 HR)
std::uint32_t ns_to_raw_lr(double t_ns) {
    return static_cast<std::uint32_t>(std::llround(t_ns));
}

std::uint32_t ns_to_raw_hr(double t_ns) {
    return static_cast<std::uint32_t>(std::llround(t_ns * 1024.0));
}

} // namespace

void append_bytes(std::vector<std::uint8_t>& dst, ByteSpan src) {
    dst.insert(dst.end(), src.begin(), src.end());
}

std::uint64_t pack_amaneq_word(std::uint8_t tag, std::uint16_t fem_type,
                               std::uint32_t channel, std::uint32_t tdc,
                               std::uint32_t tot) {
    std::uint64_t w = (static_cast<std::uint64_t>(tag & 0x3fu) << 58);
    if (fem_type == 2 || fem_type == 5 || fem_type == 7) {
        w |= (static_cast<std::uint64_t>(channel & 0x7fu) << 51);
        w |= static_cast<std::uint64_t>(tdc & 0x1fffffffu);
        if (fem_type != 7) {
            w |= (static_cast<std::uint64_t>(tot & 0x3fffffu) << 29);
        }
    } else if (fem_type == 6) {
        w |= (static_cast<std::uint64_t>(channel & 0xffu) << 50);
        w |= (static_cast<std::uint64_t>(tot & 0xffffu) << 34);
        w |= (static_cast<std::uint64_t>(tdc & 0x7ffffu) << 15);
    } else if (fem_type == 3) {
        w |= (static_cast<std::uint64_t>(channel & 0x7fu) << 51);
        w |= (static_cast<std::uint64_t>(tot & 0xffffu) << 35);
        w |= (static_cast<std::uint64_t>(tdc & 0x7ffffu) << 16);
    } else if (fem_type == 1) {
        w |= (static_cast<std::uint64_t>(channel & 0x7fu) << 51);
        w |= (static_cast<std::uint64_t>(tot & 0xffu) << 43);
        w |= (static_cast<std::uint64_t>(tdc & 0x7ffffu) << 24);
    } else {
        throw std::runtime_error("unsupported fem_type in pack_amaneq_word");
    }
    return w;
}

std::pair<std::uint64_t, std::uint64_t> pack_amaneq_delimiters(
    std::uint32_t heartbeat_24bit, std::uint16_t flags, std::uint64_t second_low) {
    const std::uint64_t d1 = (static_cast<std::uint64_t>(0x1cu) << 58) |
                             (static_cast<std::uint64_t>(flags) << 40) |
                             (static_cast<std::uint64_t>(heartbeat_24bit) & 0xffffffull);
    const std::uint64_t d2 = (static_cast<std::uint64_t>(0x1eu) << 58) |
                             (second_low & 0x03ffffffffffffffull);
    return {d1, d2};
}

std::vector<std::uint8_t> make_custom_record(std::string_view magic8,
                                             std::uint16_t flags,
                                             ByteSpan extra_header,
                                             ByteSpan payload) {
    const auto header_len = static_cast<std::uint16_t>(16 + extra_header.size());
    const auto total_len = static_cast<std::uint32_t>(header_len + payload.size());
    std::vector<std::uint8_t> out;
    out.reserve(total_len);
    append_le<std::uint64_t>(out, magic64_le(magic8));
    append_le<std::uint32_t>(out, total_len);
    append_le<std::uint16_t>(out, header_len);
    append_le<std::uint16_t>(out, flags);
    append_bytes(out, extra_header);
    append_bytes(out, payload);
    return out;
}

std::vector<std::uint8_t> make_filesnk_v1(std::uint64_t run, std::uint16_t header_len) {
    if (header_len < 32) throw std::runtime_error("FILESNK header_len < 32");
    std::vector<std::uint8_t> extra(header_len - 16, 0);
    for (int i = 0; i < 8; ++i) {
        extra[8 + i] = static_cast<std::uint8_t>((run >> (8 * i)) & 0xffu);
    }
    return make_custom_record("FILESNK", 0, extra, {});
}

std::vector<std::uint8_t> make_filetrl_v1(std::uint64_t run, std::uint16_t header_len) {
    if (header_len < 32) throw std::runtime_error("FILETRL header_len < 32");
    std::vector<std::uint8_t> extra(header_len - 16, 0);
    for (int i = 0; i < 8; ++i) {
        extra[8 + i] = static_cast<std::uint8_t>((run >> (8 * i)) & 0xffu);
    }
    return make_custom_record("FILETRL", 0, extra, {});
}

std::vector<std::uint8_t> make_hbf_v1(Span<const std::uint64_t> words) {
    std::vector<std::uint8_t> payload;
    payload.reserve(words.size() * 8);
    for (std::uint64_t w : words) append_le<std::uint64_t>(payload, w);
    return make_custom_record("HRTBEAT", 0, {}, payload);
}

std::vector<std::uint8_t> make_stf_v1(std::uint32_t tf_id, std::uint32_t fem_type,
                                      std::uint32_t fem_id, ByteSpan children,
                                      std::uint16_t flags) {
    std::vector<std::uint8_t> extra;
    extra.reserve(32);
    append_le<std::uint32_t>(extra, tf_id);
    append_le<std::uint32_t>(extra, fem_type);
    append_le<std::uint32_t>(extra, fem_id);
    extra.resize(32, 0);
    return make_custom_record("SUBTIME", flags, extra, children);
}

std::vector<std::uint8_t> make_trgtime_v1(
    Span<const std::pair<std::uint32_t, std::uint32_t>> triggers) {
    std::vector<std::uint8_t> payload;
    payload.reserve(triggers.size() * 8);
    for (const auto& [tick, raw_type] : triggers) {
        append_le<std::uint32_t>(payload, tick);
        append_le<std::uint32_t>(payload, raw_type);
    }
    return make_custom_record("TRGTIME", 0, {}, payload);
}

std::vector<std::uint8_t> make_fltlogi_v1(std::uint32_t tf_id,
                                          std::uint32_t declared_triggers,
                                          ByteSpan children) {
    std::vector<std::uint8_t> extra;
    extra.reserve(40);
    append_le<std::uint32_t>(extra, tf_id);
    append_le<std::uint32_t>(extra, declared_triggers);
    extra.resize(40, 0);
    return make_custom_record("FLTLOGI", 0, extra, children);
}

std::vector<std::uint8_t> make_timefrm_v1(std::uint32_t tf_id,
                                          std::uint32_t expected_sources,
                                          std::uint16_t tf_type,
                                          ByteSpan children) {
    std::vector<std::uint8_t> extra;
    extra.reserve(8);
    append_le<std::uint32_t>(extra, tf_id);
    append_le<std::uint32_t>(extra, expected_sources);
    return make_custom_record("TIMEFRM", tf_type, extra, children);
}

std::vector<std::uint8_t> build_multi_hbf_wrap_full_stream(std::uint64_t run) {
    std::vector<std::uint8_t> stream;
    append_bytes(stream, make_filesnk_v1(run));
    for (unsigned i = 0; i < 3; ++i) {
        const auto tf = 500u + i;
        const auto [d1, d2] = pack_amaneq_delimiters((0xfffffeu + i) & 0xffffffu, 0);
        std::vector<std::uint8_t> children;
        std::vector<std::uint64_t> lr, hr;
        if (!i) {
            std::vector<std::pair<std::uint32_t, std::uint32_t>> triggers{{131050u, 0xaa000001u}};
            append_bytes(children, make_fltlogi_v1(tf, 1, make_trgtime_v1(triggers)));
            lr.push_back(pack_amaneq_word(0x0b, 6, 10, 131040u * 4u, 25));
            lr.push_back(pack_amaneq_word(0x0d, 6, 10, 131046u * 4u, 0));
            hr.push_back(pack_amaneq_word(0x0b, 7, 3, (131050u << 12) | 123u, 0));
        } else if (i == 1) {
            lr.push_back(pack_amaneq_word(0x0b, 6, 11, 15u * 4u, 30));
            lr.push_back(pack_amaneq_word(0x19, 6, 0, 500u * 4u, 0));
        }
        for (auto* words : {&lr, &hr}) {
            words->push_back(d1);
            words->push_back(d2);
        }
        append_bytes(children, make_stf_v1(tf, 6, 0xc0a802a0u, make_hbf_v1(lr)));
        append_bytes(children, make_stf_v1(tf, 7, 0xc0a802a9u, make_hbf_v1(hr)));
        append_bytes(stream, make_timefrm_v1(tf, 2, 0, children));
    }
    append_bytes(stream, make_filetrl_v1(run));
    return stream;
}

std::vector<std::uint8_t> build_meta_slice_edge_stream(std::uint64_t run) {
    std::vector<std::uint8_t> stream;
    append_bytes(stream, make_filesnk_v1(run));

    const std::uint32_t tf_id = 777;
    const std::uint32_t hb_id = 12345;
    const auto [d1_lr, d2_lr] = pack_amaneq_delimiters(hb_id, 0);
    const auto [d1_hr, d2_hr] = pack_amaneq_delimiters(hb_id, 0);

    std::vector<std::pair<std::uint32_t, std::uint32_t>> trgs{
        {20u, 0xaa000000u},
        {300u, 0xaa000000u},
        {380u, 0xaa000000u},
        {131000u, 0xaa000000u},
    };

    {
        std::vector<std::uint8_t> children;
        const auto trg = make_trgtime_v1(trgs);
        append_bytes(children, make_fltlogi_v1(tf_id, 4, trg));

        std::uint64_t delims_lr[2] = {d1_lr, d2_lr};
        std::uint64_t delims_hr[2] = {d1_hr, d2_hr};
        append_bytes(children, make_stf_v1(tf_id, 6, 0xc0a802a0u, make_hbf_v1(delims_lr)));
        append_bytes(children, make_stf_v1(tf_id, 5, 0xc0a802a9u, make_hbf_v1(delims_hr)));
        append_bytes(stream, make_timefrm_v1(tf_id, 2, 1 /* META */, children));
    }

    const std::uint32_t hit_ticks[4] = {0, 340, 340, 131010};
    for (int s = 0; s < 4; ++s) {
        std::vector<std::uint8_t> children;
        std::vector<std::uint64_t> lr_words;
        std::vector<std::uint64_t> hr_words;
        if (s > 0) {
            lr_words.push_back(pack_amaneq_word(0x0b, 6, 5, hit_ticks[s] * 4u, 40));
            hr_words.push_back(pack_amaneq_word(0x0b, 5, 2, hit_ticks[s] << 12, 100));
        }
        lr_words.push_back(d1_lr);
        lr_words.push_back(d2_lr);
        hr_words.push_back(d1_hr);
        hr_words.push_back(d2_hr);
        append_bytes(children, make_stf_v1(tf_id, 6, 0xc0a802a0u, make_hbf_v1(lr_words)));
        append_bytes(children, make_stf_v1(tf_id, 5, 0xc0a802a9u, make_hbf_v1(hr_words)));
        append_bytes(stream, make_timefrm_v1(tf_id, 2, 2 /* SLICE */, children));
    }

    append_bytes(stream, make_filetrl_v1(run));
    return stream;
}

SynthCalibPaths create_synth_calib_dir(const fs::path& dir, const SynthCalibOptions& opts) {
    fs::create_directories(dir);

    // 1. 0-based 4-column gr.map
    {
        std::ofstream out(dir / "gr.map");
        out << "# Synthetic 0-based GR wiring map (X1/X2: 0..191, U1/U2: 0..207)\n"
            << "vdc.x1 0-191 0x02a0 0-191\n"
            << "vdc.u1 0-207 0x02a1 0-207\n"
            << "vdc.x2 0-191 0x02a2 0-191\n"
            << "vdc.u2 0-207 0x02a3 0-207\n"
            << "pla_str.ps1 L-R 0x02a9 0-1\n"
            << "pla_str.ps2 L-R 0x02a9 2-3\n"
            << "pla_str.ps3 L-R 0x02a9 4-5\n"
            << "pla_att.ps1 L-R 0x02a8 0-1\n"
            << "pla_att.ps2 L-R 0x02a8 2-3\n"
            << "pla_att.ps3 L-R 0x02a8 4-5\n"
            << "rf 0 0x02a9 10\n";
    }

    // 2. Time calibration tables (exact power-of-2 slopes in float!)
    {
        std::ofstream out(dir / "vdc_tcal.dat");
        for (int i = 0; i < 800; ++i) {
            out << "0.0 1.0\n";
        }
    }
    {
        std::ofstream out(dir / "pla_str_tcal.dat");
        for (int i = 0; i < 6; ++i) {
            out << "0.0 0.0009765625\n"; // exact 1/1024 ns/tick for HR type 5
        }
    }
    {
        std::ofstream out(dir / "pla_att_tcal.dat");
        for (int i = 0; i < 6; ++i) {
            out << "0.0 1.0\n";
        }
    }
    {
        std::ofstream out(dir / "rf_tcal.dat");
        out << "0.0 0.0009765625\n";
    }

    // 3. Linear uniform X-t drift tables: dt in [-250, +50] ns -> length_cm in [0.0, 1.0] cm
    for (const char* name : {"x1.dat", "u1.dat", "x2.dat", "u2.dat"}) {
        std::ofstream out(dir / name);
        out << std::setprecision(10);
        constexpr int kKnots = 301;
        out << kKnots << '\n';
        for (int i = 0; i < kKnots; ++i) {
            const double t = kXtTMin + static_cast<double>(i);
            const double cm = (t - kXtTMin) / (kXtTMax - kXtTMin) * (kXtMaxDriftMm / 10.0);
            out << t << ' ' << cm << '\n';
        }
    }

    // 4. geometry.yaml & plane.yaml (1-based `center` -> converted to 0-based `center_wire = center - 1.0`)
    {
        std::ofstream out(dir / "geometry.yaml");
        out << "position: [0.0, 0.0, 0.0]\n"
            << "angle: " << opts.plane_angle_offset_deg << '\n'
            << "turned: 0\n";
    }
    {
        std::ofstream out(dir / "plane.yaml");
        out << "- x1:\n"
            << "    z: -180.0\n"
            << "    nWire: 192\n"
            << "    cellSize: 6.0\n"
            << "    angle: 0.0\n"
            << "    center: 96.5\n"
            << "- u1:\n"
            << "    z: -140.0\n"
            << "    nWire: 208\n"
            << "    cellSize: 6.0\n"
            << "    angle: 48.2\n"
            << "    center: 104.5\n"
            << "- x2:\n"
            << "    z: 140.0\n"
            << "    nWire: 192\n"
            << "    cellSize: 6.0\n"
            << "    angle: 0.0\n"
            << "    center: 96.5\n"
            << "- u2:\n"
            << "    z: 180.0\n"
            << "    nWire: 208\n"
            << "    cellSize: 6.0\n"
            << "    angle: 48.2\n"
            << "    center: 104.5\n";
    }

    // 5. v2.0 3-section calib.conf
    const fs::path conf_path = dir / "calib.conf";
    {
        std::ofstream out(conf_path);
        out << std::setprecision(12)
            << "[detector]\n"
            << "vdc_id_offsets = 0, 192, 400, 592\n"
            << "runs = " << opts.runs << '\n'
            << "trigger_window_4ns = -125:125\n"
            << "pl_ref = ps2\n"
            << "pl_coincidence_ns = 50.0\n"
            << "vdc_dt_ns = -250.0:50.0/1500\n"
            << "bld_vdc_offset_ns = " << opts.bld_vdc_offset_ns << '\n'
            << "\n"
            << "[analysis]\n"
            << "rf = " << (opts.rf_enabled ? "true" : "false") << '\n'
            << "save_detail = " << opts.save_detail << '\n'
            << "cluster_time_window_ns = 200.0\n"
            << "cluster_hits = 2:6\n"
            << "cluster_min_wires = 3\n"
            << "track_seed_window_ns = 10.0\n"
            << "track_max_ssr = 10.0\n"
            << "thx_gate_deg = " << opts.thx_gate_deg << '\n'
            << "y_proj_z_mm = " << opts.y_proj_z_mm << '\n'
            << "y_gate_mm = " << opts.y_gate_mm << '\n'
            << "kev_per_mm = " << opts.kev_per_mm << '\n'
            << "central_momentum_mev_c = " << opts.central_momentum_mev_c << '\n'
            << "particle_mass_mev = " << opts.particle_mass_mev << '\n'
            << "focal_dispersion_mm_per_pct = " << opts.focal_dispersion_mm_per_pct << '\n'
            << "\n"
            << "[hist]\n"
            << "enabled = " << (opts.hist_enabled ? "true" : "false") << '\n'
            << "focal_x_mm = -600.0:600.0/1200\n"
            << "focal_thx_deg = -15.0:15.0/300\n"
            << "focal_thy_deg = -10.0:10.0/200\n";
    }

    return SynthCalibPaths{dir, conf_path};
}

std::vector<std::uint8_t> build_synth_physics_dat(const SynthRunSpec& spec,
                                                  const gr::DetectorCalib& calib,
                                                  double drift_slope_mm_per_wire) {
    std::vector<std::uint8_t> stream;
    append_bytes(stream, make_filesnk_v1(spec.run));

    for (std::size_t ei = 0; ei < spec.events.size(); ++ei) {
        const auto& ev = spec.events[ei];
        const std::uint32_t tf_id = static_cast<std::uint32_t>(1000 + ei);
        const std::uint32_t hb_id = ev.hbf_id;
        const auto [d1, d2] = pack_amaneq_delimiters(hb_id, 0);

        const double t_ref_ns = static_cast<double>(ev.trigger_tick_4ns) * 4.0;
        const double a_slope = std::tan(ev.thx_deg * detail_math::kDegToRad);
        const double b_slope = std::tan(ev.thy_deg * detail_math::kDegToRad);
        // Invert beam_tilt_deg rotation from focal-plane (a_slope, b_slope) to VDC frame (ax, by)
        const double tilt_rad = calib.geometry.beam_tilt_deg * detail_math::kDegToRad;
        const double sin_t = std::sin(tilt_rad);
        const double cos_t = std::cos(tilt_rad);
        const double ax = (a_slope * cos_t - sin_t) / (cos_t + a_slope * sin_t);
        const double by = b_slope * (cos_t - ax * sin_t);

        // Per-FEM word vectors for the 10 expected FEMs (0x02a0..0x02a9)
        std::array<std::vector<std::uint64_t>, 10> fem_words{};

        if (ev.emit_vdc) {
            for (int p = 0; p < 4; ++p) {
                const auto& pg = calib.geometry.planes[static_cast<std::size_t>(p)];
                const double pos_mm = pg.cos_angle * (ev.x_fp_mm + ax * pg.z_mm) +
                                      pg.sin_angle * (ev.y_fp_mm + by * pg.z_mm);
                const double pos_wire = (pos_mm - pg.offset_mm) / pg.pitch_mm + pg.center_wire;
                const int w0 = static_cast<int>(std::floor(pos_wire)) - 1;
                for (int k = 0; k < 4; ++k) {
                    const int wire = w0 + k;
                    if (wire < 0 || wire >= pg.nwire) continue;
                    const double signed_drift = (static_cast<double>(wire) - pos_wire) * drift_slope_mm_per_wire;
                    const double abs_drift = std::abs(signed_drift);
                    const double dt_ns = drift_mm_to_dt_ns(abs_drift) + ev.vdc_extra_dt_ns;
                    const double t_ns = t_ref_ns + dt_ns;
                    if (t_ns > 0.0) {
                        fem_words[static_cast<std::size_t>(p)].push_back(
                            pack_amaneq_word(0x0b, 6, static_cast<std::uint32_t>(wire),
                                             ns_to_raw_lr(t_ns), 35));
                    }
                }
            }
        }

        // Plastics straight (FEM 0x02a9, type 5 HR) & attenuated (FEM 0x02a8, type 6 LR)
        if (ev.emit_pl_ref) {
            const double t_l = t_ref_ns + 0.5 * ev.ps_tdiff_ns;
            const double t_r = t_ref_ns - 0.5 * ev.ps_tdiff_ns;
            fem_words[9].push_back(pack_amaneq_word(0x0b, 5, 2, ns_to_raw_hr(t_l), ns_to_raw_hr(ev.ps_tot_l_ns)));
            fem_words[9].push_back(pack_amaneq_word(0x0b, 5, 3, ns_to_raw_hr(t_r), ns_to_raw_hr(ev.ps_tot_r_ns)));
            if (ev.emit_double_pl_ref) {
                const double t2 = t_ref_ns + 80.0;
                fem_words[9].push_back(pack_amaneq_word(0x0b, 5, 2, ns_to_raw_hr(t2), ns_to_raw_hr(ev.ps_tot_l_ns)));
                fem_words[9].push_back(pack_amaneq_word(0x0b, 5, 3, ns_to_raw_hr(t2), ns_to_raw_hr(ev.ps_tot_r_ns)));
            }
        }
        if (ev.emit_ps1_str) {
            const double t_l = t_ref_ns + 0.5 * ev.ps_tdiff_ns;
            const double t_r = t_ref_ns - 0.5 * ev.ps_tdiff_ns;
            fem_words[9].push_back(pack_amaneq_word(0x0b, 5, 0, ns_to_raw_hr(t_l), ns_to_raw_hr(ev.ps_tot_l_ns)));
            fem_words[9].push_back(pack_amaneq_word(0x0b, 5, 1, ns_to_raw_hr(t_r), ns_to_raw_hr(ev.ps_tot_r_ns)));
        }
        if (ev.emit_ps3_str) {
            const double t_l = t_ref_ns + 0.5 * ev.ps_tdiff_ns;
            const double t_r = t_ref_ns - 0.5 * ev.ps_tdiff_ns;
            fem_words[9].push_back(pack_amaneq_word(0x0b, 5, 4, ns_to_raw_hr(t_l), ns_to_raw_hr(ev.ps_tot_l_ns)));
            fem_words[9].push_back(pack_amaneq_word(0x0b, 5, 5, ns_to_raw_hr(t_r), ns_to_raw_hr(ev.ps_tot_r_ns)));
        }
        if (ev.emit_ps_att) {
            const double t_l = t_ref_ns + 0.5 * ev.ps_tdiff_ns;
            const double t_r = t_ref_ns - 0.5 * ev.ps_tdiff_ns;
            for (std::uint32_t ps = 0; ps < 3; ++ps) {
                fem_words[8].push_back(pack_amaneq_word(0x0b, 6, ps * 2u, ns_to_raw_lr(t_l), 36));
                fem_words[8].push_back(pack_amaneq_word(0x0b, 6, ps * 2u + 1u, ns_to_raw_lr(t_r), 64));
            }
        }
        for (double rf_off : ev.rf_offsets_ns) {
            fem_words[9].push_back(pack_amaneq_word(0x0b, 5, 10, ns_to_raw_hr(t_ref_ns + rf_off), ns_to_raw_hr(10.0)));
        }

        if (spec.full_mode) {
            std::vector<std::uint8_t> children;
            std::vector<std::pair<std::uint32_t, std::uint32_t>> trgs{{ev.trigger_tick_4ns, 0xaa000000u}};
            append_bytes(children, make_fltlogi_v1(tf_id, 1, make_trgtime_v1(trgs)));
            for (std::size_t f = 0; f < 10; ++f) {
                auto words = std::move(fem_words[f]);
                words.push_back(d1);
                words.push_back(d2);
                const std::uint32_t ftype = (f == 9) ? 5u : 6u;
                append_bytes(children, make_stf_v1(tf_id, ftype, 0xc0a802a0u + static_cast<std::uint32_t>(f),
                                                   make_hbf_v1(words)));
            }
            append_bytes(stream, make_timefrm_v1(tf_id, 10, 0 /* FULL */, children));
        } else {
            // META frame
            {
                std::vector<std::uint8_t> children;
                std::vector<std::pair<std::uint32_t, std::uint32_t>> trgs{{ev.trigger_tick_4ns, 0xaa000000u}};
                append_bytes(children, make_fltlogi_v1(tf_id, 1, make_trgtime_v1(trgs)));
                std::uint64_t delims[2] = {d1, d2};
                for (std::size_t f = 0; f < 10; ++f) {
                    const std::uint32_t ftype = (f == 9) ? 5u : 6u;
                    append_bytes(children, make_stf_v1(tf_id, ftype, 0xc0a802a0u + static_cast<std::uint32_t>(f),
                                                       make_hbf_v1(delims)));
                }
                append_bytes(stream, make_timefrm_v1(tf_id, 10, 1 /* META */, children));
            }
            // SLICE frame
            {
                std::vector<std::uint8_t> children;
                for (std::size_t f = 0; f < 10; ++f) {
                    auto words = std::move(fem_words[f]);
                    words.push_back(d1);
                    words.push_back(d2);
                    const std::uint32_t ftype = (f == 9) ? 5u : 6u;
                    append_bytes(children, make_stf_v1(tf_id, ftype, 0xc0a802a0u + static_cast<std::uint32_t>(f),
                                                       make_hbf_v1(words)));
                }
                append_bytes(stream, make_timefrm_v1(tf_id, 10, 2 /* SLICE */, children));
            }
        }
    }

    append_bytes(stream, make_filetrl_v1(spec.run));
    return stream;
}

std::vector<SynthPhysicsEvent> make_synth_peak_events(std::size_t n_events,
                                                      double mean_x_mm,
                                                      double sigma_x_mm,
                                                      double c1_aberr_mm_per_deg,
                                                      double c2_aberr_mm_per_deg2,
                                                      std::uint32_t seed,
                                                      bool include_pileup_and_missing_ref) {
    std::mt19937 rng(seed);
    std::normal_distribution<double> dx(0.0, sigma_x_mm);
    std::uniform_real_distribution<double> dthx(-4.0, 4.0);
    std::uniform_real_distribution<double> dy(-8.0, 8.0);
    std::uniform_real_distribution<double> dthy(-2.0, 2.0);

    std::vector<SynthPhysicsEvent> out;
    out.reserve(n_events);
    for (std::size_t i = 0; i < n_events; ++i) {
        SynthPhysicsEvent ev{};
        ev.hbf_id = static_cast<std::uint32_t>(100 + i);
        ev.trigger_tick_4ns = 500u;
        const double thx = dthx(rng);
        const double x_true = mean_x_mm + dx(rng);
        // Apply aberration so x_corr = x_meas + c1 * thx + c2 * thx^2 == x_true
        ev.x_fp_mm = x_true - c1_aberr_mm_per_deg * thx - c2_aberr_mm_per_deg2 * thx * thx;
        ev.y_fp_mm = dy(rng);
        ev.thx_deg = thx;
        ev.thy_deg = dthy(rng);
        ev.rf_offsets_ns = {12.5};

        if (include_pileup_and_missing_ref) {
            if (i % 17 == 5) {
                ev.emit_pl_ref = false;
            } else if (i % 17 == 11) {
                ev.emit_double_pl_ref = true;
            }
        }
        out.push_back(std::move(ev));
    }
    return out;
}

void write_file_bytes(const fs::path& path, ByteSpan data) {
    if (!path.parent_path().empty()) {
        fs::create_directories(path.parent_path());
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) throw std::runtime_error("cannot write file: " + path.string());
    if (!data.empty()) {
        out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    }
    if (!out) throw std::runtime_error("failed writing file: " + path.string());
}

std::string file_sha256_hex(const fs::path& path) {
    return gr::sha256_file_hex(path);
}

} // namespace gr::synth
