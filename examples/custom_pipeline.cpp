// Stage-by-stage API example: stop the built-in pipeline after drift calibration
// and inspect 0-based VDC PlaneHit entries directly.
#include <gr/decode.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <exception>
#include <iostream>

int main(int argc, char** argv) try {
    if (argc != 3) {
        std::cerr << "usage: custom_pipeline INPUT CALIB.conf|CALIB_DIR\n";
        return 2;
    }

    auto cfg = gr::load_calib(argv[2]);
    // Run mapping, time calibration, and drift calibration only.
    cfg.pipeline_opts.enable_clustering = false;
    cfg.pipeline_opts.enable_tracking = false;
    cfg.pipeline_opts.enable_spectrum = false;

    std::uint64_t events = 0;
    std::array<std::uint64_t, 4> hits_per_plane{};
    std::array<std::uint64_t, 4> finite_drift_per_plane{};
    std::array<std::int16_t, 4> min_wire{{32767, 32767, 32767, 32767}};
    std::array<std::int16_t, 4> max_wire{{-1, -1, -1, -1}};

    gr::for_each_event(argv[1], cfg, [&](gr::EventView e) {
        ++events;
        if (e.reference_count() != 1) return;

        for (const auto& h : e.plane_hits()) {
            if (h.plane >= 4) continue;
            const auto p = static_cast<std::size_t>(h.plane);
            ++hits_per_plane[p];
            if (std::isfinite(h.drift_mm)) ++finite_drift_per_plane[p];
            if (h.wire < min_wire[p]) min_wire[p] = h.wire;
            if (h.wire > max_wire[p]) max_wire[p] = h.wire;
        }
    });

    static constexpr const char* kNames[4] = {"x1", "u1", "x2", "u2"};
    std::cout << "events=" << events << '\n';
    for (std::size_t p = 0; p < 4; ++p) {
        std::cout << "  " << kNames[p]
                  << ": hits=" << hits_per_plane[p]
                  << " finite_drift=" << finite_drift_per_plane[p];
        if (hits_per_plane[p] > 0) {
            std::cout << " wire_range=[" << min_wire[p] << ", " << max_wire[p] << ']';
        }
        std::cout << '\n';
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
