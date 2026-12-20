// Minimal direct-analysis example using <gr/decode.hpp>.
// Streams .dat / .grraw / .grd events in bounded RAM without writing a .root file.
#include <gr/decode.hpp>

#include <cmath>
#include <cstdint>
#include <exception>
#include <iostream>

int main(int argc, char** argv) try {
    if (argc != 3) {
        std::cerr << "usage: analysis INPUT CALIB.conf|CALIB_DIR\n";
        return 2;
    }

    const auto cfg = gr::load_calib(argv[2]);

    std::uint64_t events = 0;
    std::uint64_t good_events = 0;
    std::uint64_t ps2_single_pairs = 0;
    std::uint64_t rf_events = 0;
    double sum_x_mm = 0.0;
    double sum_thx_deg = 0.0;

    const auto result = gr::for_each_event(argv[1], cfg, [&](gr::EventView e) {
        ++events;

        const auto pla = e.plastic_summary();
        if (pla.npair[1] == 1) ++ps2_single_pairs;
        if (std::isfinite(pla.rf_time_ns)) ++rf_events;

        if (const gr::Track* trk = e.best_track()) {
            ++good_events;
            sum_x_mm += trk->x_mm;
            sum_thx_deg += trk->thx_deg();
        }
    });

    if (result.container.acquisition.differs_from(cfg.calib)) {
        std::cerr << "warning: saved event slicing differs from calibration\n";
    }

    std::cout << "events=" << events
              << " good_fit=" << good_events
              << " ps2_unique=" << ps2_single_pairs
              << " rf_timed=" << rf_events;
    if (good_events > 0) {
        std::cout << " mean_x_mm=" << (sum_x_mm / static_cast<double>(good_events))
                  << " mean_thx_deg=" << (sum_thx_deg / static_cast<double>(good_events));
    }
    std::cout << '\n';
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
