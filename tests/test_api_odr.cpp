#include <gr/decode.hpp>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;

std::uint64_t count_raw_hits_tu2(const fs::path& path);

namespace {

void check(bool ok, const std::string& msg) {
    if (!ok) throw std::runtime_error("test_api_odr failure: " + msg);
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

void append_bytes(std::vector<std::uint8_t>& dst, gr::ByteSpan src) {
    dst.insert(dst.end(), src.begin(), src.end());
}

std::vector<std::uint8_t> make_rec(std::string_view magic8,
                                   std::uint16_t flags,
                                   gr::ByteSpan extra,
                                   gr::ByteSpan payload) {
    std::vector<std::uint8_t> out;
    const auto hlen = static_cast<std::uint16_t>(16 + extra.size());
    const auto tlen = static_cast<std::uint32_t>(hlen + payload.size());
    gr::append_le<std::uint64_t>(out, gr::magic64_le(magic8));
    gr::append_le<std::uint32_t>(out, tlen);
    gr::append_le<std::uint16_t>(out, hlen);
    gr::append_le<std::uint16_t>(out, flags);
    append_bytes(out, extra);
    append_bytes(out, payload);
    return out;
}

std::uint64_t pack_w(std::uint8_t tag, std::uint16_t ftype, std::uint32_t ch, std::uint32_t tdc, std::uint32_t tot) {
    std::uint64_t w = static_cast<std::uint64_t>(tag & 0x3fu) << 58;
    if (ftype == 5) {
        w |= (static_cast<std::uint64_t>(ch & 0x7fu) << 51) |
             (static_cast<std::uint64_t>(tot & 0x3fffffu) << 29) |
             static_cast<std::uint64_t>(tdc & 0x1fffffffu);
    } else {
        w |= (static_cast<std::uint64_t>(ch & 0xffu) << 50) |
             (static_cast<std::uint64_t>(tot & 0xffffu) << 34) |
             (static_cast<std::uint64_t>(tdc & 0x7ffffu) << 15);
    }
    return w;
}

// Self-contained minimal synthetic dataset (test_api_odr links ONLY gr::header_only!)
void write_minimal_calib_and_dat(const fs::path& dir, const fs::path& dat_path) {
    fs::create_directories(dir);
    {
        std::ofstream(dir / "gr.map")
            << "vdc.x1 0-191 0x02a0 0-191\n"
            << "vdc.u1 0-207 0x02a1 0-207\n"
            << "vdc.x2 0-191 0x02a2 0-191\n"
            << "vdc.u2 0-207 0x02a3 0-207\n"
            << "pla_str.ps2 L-R 0x02a9 2-3\n";
    }
    {
        std::ofstream out(dir / "vdc_tcal.dat");
        for (int i = 0; i < 800; ++i) out << "0.0 1.0\n";
    }
    {
        std::ofstream out(dir / "pla_str_tcal.dat");
        for (int i = 0; i < 6; ++i) out << "0.0 0.0009765625\n";
    }
    for (const char* n : {"x1.dat", "u1.dat", "x2.dat", "u2.dat"}) {
        std::ofstream out(dir / n);
        out << "2\n-250.0 0.0\n50.0 1.0\n";
    }
    std::ofstream(dir / "geometry.yaml") << "position: [0, 0, 0]\nangle: 0\nturned: 0\n";
    std::ofstream(dir / "plane.yaml")
        << "- x1:\n    z: -180\n    nWire: 192\n    cellSize: 6\n    angle: 0\n    center: 96.5\n"
        << "- u1:\n    z: -140\n    nWire: 208\n    cellSize: 6\n    angle: 48.2\n    center: 104.5\n"
        << "- x2:\n    z: 140\n    nWire: 192\n    cellSize: 6\n    angle: 0\n    center: 96.5\n"
        << "- u2:\n    z: 180\n    nWire: 208\n    cellSize: 6\n    angle: 48.2\n    center: 104.5\n";
    std::ofstream(dir / "calib.conf")
        << "[detector]\n"
        << "vdc_id_offsets = 0, 192, 400, 592\n"
        << "fems = 0xc0a802a0-0xc0a802a3:6, 0xc0a802a9:5\n"
        << "[analysis]\n"
        << "rf = false\n";

    std::vector<std::uint8_t> stream;
    std::vector<std::uint8_t> fsnk(288, 0);
    for (int i = 0; i < 8; ++i) fsnk[8 + i] = static_cast<std::uint8_t>((9600u >> (8 * i)) & 0xffu);
    append_bytes(stream, make_rec("FILESNK", 0, fsnk, {}));

    const std::uint64_t d1 = (0x1cull << 58) | 100ull;
    const std::uint64_t d2 = (0x1eull << 58);

    std::vector<std::uint8_t> meta_children;
    std::vector<std::uint8_t> trg_pay;
    gr::append_le<std::uint32_t>(trg_pay, 500u);
    gr::append_le<std::uint32_t>(trg_pay, 0xaa000000u);
    std::vector<std::uint8_t> flt_ex(40, 0);
    flt_ex[0] = 1;
    flt_ex[4] = 1;
    append_bytes(meta_children, make_rec("FLTLOGI", 0, flt_ex, make_rec("TRGTIME", 0, {}, trg_pay)));
    auto make_stf = [&](std::uint32_t ftype, std::uint32_t fid, const std::vector<std::uint64_t>& ws) {
        std::vector<std::uint8_t> hp;
        for (std::uint64_t w : ws) gr::append_le<std::uint64_t>(hp, w);
        std::vector<std::uint8_t> ex(32, 0);
        ex[0] = 1;
        for (int i = 0; i < 4; ++i) {
            ex[4 + i] = static_cast<std::uint8_t>((ftype >> (8 * i)) & 0xffu);
            ex[8 + i] = static_cast<std::uint8_t>((fid >> (8 * i)) & 0xffu);
        }
        return make_rec("SUBTIME", 0, ex, make_rec("HRTBEAT", 0, {}, hp));
    };
    const std::uint32_t fids[5] = {0xc0a802a0u, 0xc0a802a1u, 0xc0a802a2u, 0xc0a802a3u, 0xc0a802a9u};
    const std::uint32_t ftypes[5] = {6, 6, 6, 6, 5};
    for (int f = 0; f < 5; ++f) {
        append_bytes(meta_children, make_stf(ftypes[f], fids[f], {d1, d2}));
    }
    std::vector<std::uint8_t> tf_ex(8, 0);
    tf_ex[0] = 1;
    tf_ex[4] = 5;
    append_bytes(stream, make_rec("TIMEFRM", 1, tf_ex, meta_children));

    std::vector<std::uint8_t> slice_children;
    for (int f = 0; f < 4; ++f) {
        const std::uint32_t base = (f % 2 == 0) ? 94u : 102u;
        const std::uint32_t dts[4] = {1875u, 1775u, 1775u, 1875u};
        std::vector<std::uint64_t> ws;
        for (int k = 0; k < 4; ++k) {
            ws.push_back(pack_w(0x0b, 6, base + static_cast<std::uint32_t>(k), dts[k], 30));
        }
        ws.push_back(d1);
        ws.push_back(d2);
        append_bytes(slice_children, make_stf(6, fids[f], ws));
    }
    {
        std::vector<std::uint64_t> ws{
            pack_w(0x0b, 5, 2, 2000u * 1024u, 36u * 1024u),
            pack_w(0x0b, 5, 3, 2000u * 1024u, 64u * 1024u),
            d1, d2};
        append_bytes(slice_children, make_stf(5, fids[4], ws));
    }
    append_bytes(stream, make_rec("TIMEFRM", 2, tf_ex, slice_children));
    append_bytes(stream, make_rec("FILETRL", 0, fsnk, {}));

    std::ofstream out(dat_path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(stream.data()), static_cast<std::streamsize>(stream.size()));
}

} // namespace

int main() {
    TempDir td("gr_decode_test_api_odr");
    const fs::path cdir = td.path / "calib";
    const fs::path dat = td.path / "run9600.dat";
    write_minimal_calib_and_dat(cdir, dat);

    // TU2 raw count must match TU1 raw count (header-only ODR check!)
    const std::uint64_t hits_tu2 = count_raw_hits_tu2(dat);
    std::uint64_t hits_tu1 = 0;
    std::size_t raw_events = 0;
    gr::for_each_raw_event(dat, [&](const gr::EventBatch& batch, std::size_t slot) {
        hits_tu1 += batch.event_raw_hits(slot).size();
        ++raw_events;
    }, {}, 13);
    check(raw_events == 1 && hits_tu1 == 18 && hits_tu2 == hits_tu1, "multi-TU for_each_raw_event matches");

    // Layer 3 for_each_event with EventView helpers
    const gr::CalibConfig cfg = gr::load_calib(cdir);
    std::size_t ev_count = 0;
    gr::for_each_event(dat, cfg, [&](gr::EventView ev) {
        check(ev.run() == 9600 && ev.hbf_id() == 100u && ev.trigger_time_4ns() == 500u, "EventView metadata");
        check(ev.reference_count() == 1, "unique reference");
        const auto ps = ev.plastic_summary();
        check(ps.npair[1] == 1 && std::abs(ps.tot_geo_ns[1] - 48.0) < 1e-3, "EventView::plastic_summary()");
        const gr::Track* best = ev.best_track();
        check(best != nullptr, "EventView::best_track() found");
        check(std::isfinite(best->x_mm), "finite x_mm");
        ++ev_count;
    });
    check(ev_count == 1, "for_each_event visited 1 event");

    std::cout << "test_api_odr OK\n";
    return 0;
}
