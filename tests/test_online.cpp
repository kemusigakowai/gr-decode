#include "gr/online.hpp"
#include "gr/endian.hpp"
#include "gr/storage.hpp"
#include "synth_nestdaq.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <zmq.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <numeric>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

void check(bool ok, const std::string& msg) {
    if (!ok) throw std::runtime_error("test_online failure: " + msg);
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

void send_frame_zmq(void* sock, const std::vector<std::uint8_t>& frame, int flags = 0) {
    const int rc = zmq_send(sock, frame.data(), frame.size(), flags);
    check(rc == static_cast<int>(frame.size()), "zmq_send frame succeeded");
}

void test_zmq_loopback_xthx_and_capture() {
    TempDir td("gr_decode_test_online");
    const auto cp = gr::synth::create_synth_calib_dir(td.path / "calib");
    const auto cfg = gr::load_calib(cp.dir);

    const fs::path raw_cap = td.path / "capture.grraw";

    gr::OnlineDqmOptions opts{};
    opts.zmq_endpoint = "tcp://127.0.0.1:*";
    opts.pattern = gr::ZmqPattern::PushPull;
    opts.zmq_bind = true;
    opts.raw_capture_output = raw_cap;
    opts.allow_overwrite = true;
    opts.max_dqm_queue_messages = 1024;
    opts.http_port = 0;
    opts.enable_http = true;
    opts.calib = &cfg.calib;
    opts.pipeline_opts = cfg.pipeline_opts;
    std::vector<gr::EventBatch> decoded;
    opts.on_decoded_batch = [&](gr::EventBatch&& batch) { decoded.emplace_back(std::move(batch)); };

    check(gr::OnlineDqmOptions{}.pattern == gr::ZmqPattern::PubSub,
          "OnlineDqmOptions defaults to PubSub");

    gr::OnlineDqmSession session(opts);
    session.start();
    const std::string ep = session.bound_zmq_endpoint();
    check(!ep.empty(), "bound ZMQ endpoint non-empty");
    check(session.bound_http_port() > 0, "bound HTTP port > 0");

    // Push synthetic META+SLICE multipart messages directly over ZMQ
    void* ctx = zmq_ctx_new();
    check(ctx != nullptr, "zmq_ctx_new");
    void* push = zmq_socket(ctx, ZMQ_PUSH);
    check(push != nullptr, "zmq_socket PUSH");
    int sndtimeo = 2000;
    zmq_setsockopt(push, ZMQ_SNDTIMEO, &sndtimeo, sizeof(sndtimeo));
    check(zmq_connect(push, ep.c_str()) == 0, "zmq_connect");

    const auto events = gr::synth::make_synth_peak_events(25, 10.0, 1.0, 0.0, 0.0, 99, false);
    gr::synth::SynthRunSpec spec{};
    spec.run = 9800;
    spec.events = events;
    const auto full_stream = gr::synth::build_synth_physics_dat(spec, cfg.calib);

    // Extract top-level TIMEFRM records (skip FILESNK/FILETRL) and send each META+SLICE pair
    std::vector<std::vector<std::uint8_t>> timefrms;
    {
        gr::TopLevelStreamReader reader{};
        reader.feed(full_stream, [&](const gr::RecordView& r) {
            if (r.header.kind == gr::RecordKind::TimeFrameV1 ||
                r.header.kind == gr::RecordKind::TimeFrameV0) {
                timefrms.emplace_back(r.raw_bytes.begin(), r.raw_bytes.end());
            }
        });
        reader.finish();
    }
    check(timefrms.size() == 50, "extracted 25 META + 25 SLICE frames");

    std::uint64_t sent_msgs = 0;
    for (std::size_t i = 0; i + 1 < timefrms.size(); i += 2) {
        send_frame_zmq(push, timefrms[i], ZMQ_SNDMORE);
        send_frame_zmq(push, timefrms[i + 1], 0);
        ++sent_msgs;
    }

    session.wait_until_idle(sent_msgs, 10000);
    session.stop();
    zmq_close(push);
    zmq_ctx_term(ctx);

    const auto snap = session.snapshot();
    std::size_t delivered = 0;
    for (const auto& batch : decoded) {
        delivered += batch.num_events();
        check(!batch.tracks.empty() && !batch.plane_hits.empty(), "decoded batch includes reconstruction");
    }
    check(delivered == 25, "consumer gets all events without changing DQM counters");
    check(snap.lifetime_messages == sent_msgs, "all messages received");
    check(snap.raw_capture_messages == sent_msgs && snap.raw_capture_write_errors == 0,
          "--save capture recorded all messages cleanly");
    check(snap.display_events == 25 && snap.lifetime_events == 25,
          "all 25 synthetic events reconstructed online");
    check(snap.lifetime_good_tracks == 25 && snap.display_good_tracks == 25,
          "all 25 events produced good_fit tracks");
    check(snap.xthx_thx_min_deg < 0.0 && snap.xthx_thx_max_deg > 0.0,
          "xthx heatmap axis is in deg");
    const std::uint64_t xthx_sum = std::accumulate(
        snap.xthx_heatmap.begin(), snap.xthx_heatmap.end(), std::uint64_t{0});
    check(xthx_sum == 25, "xthx deg heatmap filled with 25 good tracks");

    check(fs::exists(raw_cap) && fs::file_size(raw_cap) > 0, ".grraw capture file saved on disk");
    const auto grd_path = td.path / "from_cap.grd";
    const auto gm = gr::write_grd_from_nestdaq(raw_cap, grd_path);
    check(gm.total_events == 25, ".grraw capture decodes back to all 25 events");
}

void test_failed_bind_preserves_existing_save_file() {
    TempDir td("gr_decode_test_online_h1");
    const fs::path existing = td.path / "existing.grraw";
    const std::string sentinel = "KEEP_EXISTING_CAPTURE_INTACT_1234567890";
    {
        std::ofstream out(existing, std::ios::binary);
        out << sentinel;
    }

    // Occupy a loopback TCP port to force HTTP bind failure during session.start()
    const int blocker = ::socket(AF_INET, SOCK_STREAM, 0);
    check(blocker >= 0, "create blocker socket");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    check(::bind(blocker, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0, "bind blocker");
    check(::listen(blocker, 4) == 0, "listen blocker");
    socklen_t alen = sizeof(addr);
    check(::getsockname(blocker, reinterpret_cast<sockaddr*>(&addr), &alen) == 0, "getsockname blocker");
    const std::uint16_t occupied_port = ntohs(addr.sin_port);

    gr::OnlineDqmOptions opts{};
    opts.zmq_endpoint = "tcp://127.0.0.1:*";
    opts.pattern = gr::ZmqPattern::PushPull;
    opts.zmq_bind = true;
    opts.raw_capture_output = existing;
    opts.allow_overwrite = true; // --force
    opts.http_port = occupied_port;
    opts.enable_http = true;

    bool threw = false;
    try {
        gr::OnlineDqmSession session(opts);
        session.start();
    } catch (const std::exception&) {
        threw = true;
    }
    ::close(blocker);

    check(threw, "start() threw when HTTP port was already bound");
    check(fs::exists(existing), "existing --save file was NOT deleted on startup failure");
    std::ifstream in(existing, std::ios::binary);
    const std::string got((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    check(got == sentinel, "existing --save file contents preserved untouched");
}

void test_idle_http_client_does_not_block_stop() {
    gr::OnlineDqmOptions opts{};
    opts.zmq_endpoint = "tcp://127.0.0.1:*";
    opts.pattern = gr::ZmqPattern::PushPull;
    opts.zmq_bind = true;
    opts.http_port = 0;
    opts.enable_http = true;

    gr::OnlineDqmSession session(opts);
    session.start();
    const std::uint16_t port = session.bound_http_port();
    check(port > 0, "bound HTTP port > 0 for idle client test");

    // Connect and send nothing (idle HTTP client)
    const int cli = ::socket(AF_INET, SOCK_STREAM, 0);
    check(cli >= 0, "create idle client socket");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    check(::connect(cli, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0,
          "connect idle HTTP client");

    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const auto t0 = std::chrono::steady_clock::now();
    session.stop();
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    ::close(cli);

    check(elapsed_ms < 1000,
          "stop() returned promptly with idle HTTP client (elapsed_ms=" + std::to_string(elapsed_ms) + ")");
}

void test_oversized_multipart_discarded_cleanly() {
    TempDir td("gr_decode_test_online_h8");
    const auto cp = gr::synth::create_synth_calib_dir(td.path / "calib");
    const auto cfg = gr::load_calib(cp.dir);
    const fs::path raw_cap = td.path / "h8_capture.grraw";

    gr::OnlineDqmOptions opts{};
    opts.zmq_endpoint = "tcp://127.0.0.1:*";
    opts.pattern = gr::ZmqPattern::PushPull;
    opts.zmq_bind = true;
    opts.raw_capture_output = raw_cap;
    opts.allow_overwrite = true;
    opts.enable_http = false;
    opts.calib = &cfg.calib;
    opts.pipeline_opts = cfg.pipeline_opts;

    gr::OnlineDqmSession session(opts);
    session.start();
    const std::string ep = session.bound_zmq_endpoint();

    void* ctx = zmq_ctx_new();
    check(ctx != nullptr, "zmq_ctx_new (h8)");
    void* push = zmq_socket(ctx, ZMQ_PUSH);
    check(push != nullptr, "zmq_socket PUSH (h8)");
    int sndtimeo = 5000;
    zmq_setsockopt(push, ZMQ_SNDTIMEO, &sndtimeo, sizeof(sndtimeo));
    check(zmq_connect(push, ep.c_str()) == 0, "zmq_connect (h8)");

    // 1. Send oversized 2-part multipart (33 MiB + 33 MiB = 66 MiB > 64 MiB limit)
    {
        const std::size_t part_sz = 33ULL * 1024 * 1024;
        std::vector<std::uint8_t> big(part_sz, 0x42);
        send_frame_zmq(push, big, ZMQ_SNDMORE);
        send_frame_zmq(push, big, 0);
    }

    // 2. Follow with a valid synthetic META+SLICE message
    const auto events = gr::synth::make_synth_peak_events(1, 10.0, 1.0, 0.0, 0.0, 77, false);
    gr::synth::SynthRunSpec spec{};
    spec.run = 9801;
    spec.events = events;
    const auto full_stream = gr::synth::build_synth_physics_dat(spec, cfg.calib);
    std::vector<std::vector<std::uint8_t>> timefrms;
    {
        gr::TopLevelStreamReader reader{};
        reader.feed(full_stream, [&](const gr::RecordView& r) {
            if (r.header.kind == gr::RecordKind::TimeFrameV1 ||
                r.header.kind == gr::RecordKind::TimeFrameV0) {
                timefrms.emplace_back(r.raw_bytes.begin(), r.raw_bytes.end());
            }
        });
        reader.finish();
    }
    check(timefrms.size() == 2, "extracted 1 META + 1 SLICE frame (h8)");
    send_frame_zmq(push, timefrms[0], ZMQ_SNDMORE);
    send_frame_zmq(push, timefrms[1], 0);

    session.wait_until_idle(1, 10000);
    session.stop();
    zmq_close(push);
    zmq_ctx_term(ctx);

    const auto snap = session.snapshot();
    check(!session.fatal_error().has_value(), "no fatal error after oversized multipart");
    check(snap.stream_errors >= 1, "oversized multipart counted in stream_errors");
    check(snap.lifetime_messages == 1, "only the valid message was accepted");
    check(snap.raw_capture_messages == 1, "only the valid message was written to .grraw");
    const auto gm = gr::write_grd_from_nestdaq(raw_cap, td.path / "h8_out.grd");
    check(gm.total_events == 1, "valid message after oversized multipart decodes cleanly");
}

} // namespace

int main() {
    test_zmq_loopback_xthx_and_capture();
    test_failed_bind_preserves_existing_save_file();
    test_idle_http_client_does_not_block_stop();
    test_oversized_multipart_discarded_cleanly();
    std::cout << "test_online OK\n";
    return 0;
}
