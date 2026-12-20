#include "gr/storage.hpp"
#define GR_STORAGE_DETAIL_ONLY
#include "gr/detail/storage.ipp"
#undef GR_STORAGE_DETAIL_ONLY
#include "synth_nestdaq.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

void check(bool ok, const std::string& msg) {
    if (!ok) throw std::runtime_error("test_storage failure: " + msg);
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

void test_grd_rev3_parallel_determinism_hbf_and_recovery() {
    TempDir td("gr_decode_test_storage");
    const auto cp = gr::synth::create_synth_calib_dir(td.path / "calib");
    const auto cfg = gr::load_calib(cp.dir);

    gr::synth::SynthRunSpec spec{};
    spec.run = 9200;
    spec.events = gr::synth::make_synth_peak_events(120, 15.0, 2.0, 0.0, 0.0, 123, false);
    const fs::path dat = td.path / "run9200.dat";
    gr::synth::write_file_bytes(dat, gr::synth::build_synth_physics_dat(spec, cfg.calib));

    const fs::path grd1 = td.path / "j1.grd";
    const fs::path grd4 = td.path / "j4.grd";

    gr::set_grd_jobs(1);
    const auto m1 = gr::write_grd_from_nestdaq(dat, grd1);
    gr::set_grd_jobs(4);
    const auto m4 = gr::write_grd_from_nestdaq(dat, grd4);
    gr::set_grd_jobs(1);

    check(m1.format_version == 3 && m4.format_version == 3, "GRD1 rev3 written");
    check(m1.index_complete && m4.index_complete, "index complete");
    check(m1.total_events == 120 && m4.total_events == 120, "120 events written");
    check(gr::synth::file_sha256_hex(grd1) == gr::synth::file_sha256_hex(grd4),
          "--jobs 1 vs --jobs 4 GRD output SHA-256 identical");

    // Verify full CRC32 scan
    const auto vm = gr::verify_grd_file(grd1);
    check(vm.index_complete && vm.recovered_events == 120 && vm.integrity == gr::GrdIntegrityStatus::Intact,
          "verify_grd_file intact");

    // Extract single HBF
    const fs::path hbf_grd = td.path / "hbf105.grd";
    const auto hm = gr::extract_grd_by_hbf(grd1, hbf_grd, 105u, false);
    check(hm.total_events == 1 && hm.min_hbf_id == 105u && hm.max_hbf_id == 105u,
          "extract_grd_by_hbf extracted HBF 105");

    // Truncated file recovery test
    const fs::path trunc_grd = td.path / "trunc.grd";
    {
        const auto sz = fs::file_size(grd1);
        check(sz > 64, "grd file larger than 64 bytes");
        fs::copy_file(grd1, trunc_grd);
        fs::resize_file(trunc_grd, sz - 16);
    }
    const auto tm = gr::inspect_grd_file(trunc_grd, true);
    check(!tm.index_complete, "truncated grd detected as incomplete");
    check(tm.recovered_events == 120, "truncated trailer still recovers complete verified chunks");
    check(tm.integrity == gr::GrdIntegrityStatus::MissingIndexOnly ||
              tm.integrity == gr::GrdIntegrityStatus::TruncatedChunkPayload,
          "truncated grd integrity status reported");

    // Strict inspect without recovery should throw
    bool threw = false;
    try {
        (void)gr::inspect_grd_file(trunc_grd, false);
    } catch (const std::exception&) {
        threw = true;
    }
    check(threw, "strict inspect_grd_file throws on truncated grd");
}

void test_ieee_crc32_vectors() {
    // Verify self-contained slice-by-8 IEEE 802.3 CRC32 against standard test vectors
    // and unaligned multi-slice offsets.
    auto crc32_ref = [](gr::ByteSpan data) -> std::uint32_t {
        std::uint32_t c = 0xffffffffu;
        for (std::uint8_t b : data) {
            c ^= b;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        return c ^ 0xffffffffu;
    };

    // Standard test vector: "" -> 0x00000000, "123456789" -> 0xCBF43926
    const std::string s9 = "123456789";
    const gr::ByteSpan sp9(reinterpret_cast<const std::uint8_t*>(s9.data()), s9.size());
    check(crc32_ref(gr::ByteSpan{}) == 0x00000000u, "reference empty crc32");
    check(crc32_ref(sp9) == 0xCBF43926u, "reference 123456789 crc32");
    check(gr::detail::storage::compute_crc32(gr::ByteSpan{}) == 0x00000000u,
          "compute_crc32 empty vector");
    check(gr::detail::storage::compute_crc32(sp9) == 0xCBF43926u,
          "compute_crc32 123456789 vector");

    // Direct slice-by-8 comparison across start offsets 0..7 and edge lengths
    std::vector<std::uint8_t> buf(128);
    for (std::size_t i = 0; i < buf.size(); ++i) {
        buf[i] = static_cast<std::uint8_t>((i * 37u + 13u) & 0xffu);
    }
    const std::array<std::size_t, 9> kLengths{{0, 1, 7, 8, 9, 15, 16, 17, 63}};
    for (std::size_t off = 0; off <= 7; ++off) {
        for (std::size_t len : kLengths) {
            const gr::ByteSpan sp(buf.data() + off, len);
            check(gr::detail::storage::compute_crc32(sp) == crc32_ref(sp),
                  "compute_crc32 mismatch at off=" + std::to_string(off) + " len=" + std::to_string(len));
        }
    }

    // Verify GRD footer CRC32 and chunk CRC32 match IEEE 802.3 exactly on unaligned payloads
    TempDir td("gr_decode_test_crc32");
    const fs::path dat = td.path / "crc.dat";
    gr::synth::write_file_bytes(dat, gr::synth::build_meta_slice_edge_stream(9991));
    const fs::path grd = td.path / "crc.grd";
    gr::write_grd_from_nestdaq(dat, grd);
    const auto vm = gr::verify_grd_file(grd);
    check(vm.index_complete && vm.total_events == 4, "GRD CRC32 verify passed");

    // Flip 1 byte in payload and verify CRC32 rejects corruption
    std::vector<std::uint8_t> bytes;
    {
        std::ifstream in(grd, std::ios::binary | std::ios::ate);
        const auto sz = static_cast<std::size_t>(in.tellg());
        in.seekg(0);
        bytes.resize(sz);
        in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(sz));
    }
    check(bytes.size() > 420, "grd size sufficient for bit-flip test");
    bytes[420] ^= 0x01u;
    const fs::path bad = td.path / "bad_crc.grd";
    gr::synth::write_file_bytes(bad, bytes);
    const auto bm = gr::verify_grd_file(bad);
    check(bm.integrity != gr::GrdIntegrityStatus::Intact || !bm.index_complete,
          "verify_grd_file reports corruption on single-bit flip");
    bool crc_failed = false;
    try {
        (void)gr::stream_grd_events(bad, 2048, [](gr::EventBatch&) {}, nullptr, false);
    } catch (const std::exception&) {
        crc_failed = true;
    }
    check(crc_failed, "strict stream_grd_events throws on single-bit corruption in GRD chunk");
}

void test_h3_tampered_index_and_m5_callback_exception() {
    TempDir td("gr_decode_test_h3_m5");
    const fs::path dat = td.path / "h3.dat";
    gr::synth::write_file_bytes(dat, gr::synth::build_meta_slice_edge_stream(9992));
    const fs::path grd = td.path / "h3.grd";
    gr::write_grd_from_nestdaq(dat, grd);

    std::vector<std::uint8_t> orig;
    {
        std::ifstream in(grd, std::ios::binary | std::ios::ate);
        const auto sz = static_cast<std::size_t>(in.tellg());
        in.seekg(0);
        orig.resize(sz);
        in.read(reinterpret_cast<char*>(orig.data()), static_cast<std::streamsize>(sz));
    }
    check(orig.size() >= gr::detail::storage::kGrdHeaderSize + 32, "orig grd size ok");

    auto write_u64_le = [](std::vector<std::uint8_t>& v, std::size_t pos, std::uint64_t x) {
        for (std::size_t i = 0; i < 8; ++i) v[pos + i] = static_cast<std::uint8_t>((x >> (8 * i)) & 0xffu);
    };

    // H3a: tampered idx_off near header start & huge idx_off rejected cleanly without huge allocation
    for (std::uint64_t bad_off : {static_cast<std::uint64_t>(gr::detail::storage::kGrdHeaderSize),
                                  std::numeric_limits<std::uint64_t>::max() - std::uint64_t{4},
                                  static_cast<std::uint64_t>(orig.size() - 20)}) {
        auto mutated = orig;
        write_u64_le(mutated, mutated.size() - 16, bad_off);
        const fs::path p = td.path / "bad_idx_off.grd";
        gr::synth::write_file_bytes(p, mutated);
        bool threw = false;
        try {
            (void)gr::inspect_grd_file(p, false);
        } catch (const std::bad_alloc&) {
            check(false, "H3 tampered idx_off caused std::bad_alloc");
        } catch (const std::runtime_error&) {
            threw = true;
        }
        check(threw, "H3 tampered idx_off rejected cleanly");
    }

    // H3b: tampered huge nchunks rejected cleanly without huge allocation
    {
        auto mutated = orig;
        std::uint64_t real_idx_off = 0;
        for (std::size_t i = 0; i < 8; ++i) {
            real_idx_off |= static_cast<std::uint64_t>(mutated[mutated.size() - 16 + i]) << (8 * i);
        }
        write_u64_le(mutated, static_cast<std::size_t>(real_idx_off) + 8, 0x0fffffffffffffffull);
        const fs::path p = td.path / "bad_nchunks.grd";
        gr::synth::write_file_bytes(p, mutated);
        bool threw = false;
        try {
            (void)gr::inspect_grd_file(p, false);
        } catch (const std::bad_alloc&) {
            check(false, "H3 tampered nchunks caused std::bad_alloc");
        } catch (const std::runtime_error&) {
            threw = true;
        }
        check(threw, "H3 tampered nchunks rejected cleanly");
    }

    // M5: callback throwing GrdCorruptError during salvage must propagate, not be swallowed as chunk corruption.
    {
        const fs::path trunc = td.path / "m5_trunc.grd";
        fs::copy_file(grd, trunc);
        fs::resize_file(trunc, orig.size() - 16);
        bool propagated = false;
        try {
            (void)gr::stream_grd_events(
                trunc,
                2048,
                [](gr::EventBatch&) {
                    throw gr::detail::storage::GrdCorruptError("simulated callback error");
                },
                nullptr,
                true);
        } catch (const gr::detail::storage::GrdCorruptError& ex) {
            propagated = (std::string(ex.what()) == "simulated callback error");
        }
        check(propagated, "M5 callback GrdCorruptError propagated during salvage");
    }
}

} // namespace

int main() {
    test_grd_rev3_parallel_determinism_hbf_and_recovery();
    test_ieee_crc32_vectors();
    test_h3_tampered_index_and_m5_callback_exception();
    std::cout << "test_storage OK\n";
    return 0;
}
