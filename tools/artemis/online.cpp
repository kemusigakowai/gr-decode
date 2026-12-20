// E593 GR projections: the DQM worker only produces EventBatch data.
// TClonesArray, formula evaluation, THTTP and histogram I/O all stay on the main thread.
#include "exporter.hpp"
#include <gr/online.hpp>
#include <TDirectory.h>
#include <TH1D.h>
#include <THttpServer.h>
#include <TObjArray.h>
#include <TROOT.h>
#include <TSystem.h>
#include <TTreeProjection.h>

#include <atomic>
#include <algorithm>
#include <cmath>
#include <charconv>
#include <chrono>
#include <csignal>
#include <deque>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <thread>

namespace {
namespace fs = std::filesystem;
using namespace gr::artemis;
volatile std::sig_atomic_t stopping = 0;
volatile std::sig_atomic_t clear_requested = 0;
void stop_handler(int) { stopping = 1; }
void clear_handler(int) { clear_requested = 1; }

struct Options {
    std::string endpoint, workdir, profile, calib, replay, output;
    int port = 5955;
};

Options parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string k = argv[i];
        if (k == "--help" || k == "-h") {
            std::cout << "Usage: gr-decode-artemis-online (--endpoint tcp://HOST:PORT | --replay INPUT)\n"
                      << "  --workdir ARTEMIS_USER_DIR --calib CONF --profile e593-full.artprofile\n"
                      << "  [--port 5955] [--output NEW.hist.root]\n"
                      << "Live: ZeroMQ SUB, localhost JSROOT. SIGUSR1 clears histograms, Ctrl+C stops.\n"
                      << "Replay: evaluate one file without HTTP and save --output.\n";
            std::exit(0);
        }
        if (++i >= argc) throw std::invalid_argument("missing value for " + k);
        const std::string v = argv[i];
        if (k == "--endpoint") o.endpoint = v;
        else if (k == "--workdir") o.workdir = v;
        else if (k == "--profile") o.profile = v;
        else if (k == "--calib") o.calib = v;
        else if (k == "--output") o.output = v;
        else if (k == "--replay") o.replay = v;
        else if (k == "--port") {
            const auto end = v.data() + v.size();
            const auto r = std::from_chars(v.data(), end, o.port);
            require(r.ec == std::errc{} && r.ptr == end && o.port > 0 && o.port <= 65535, "invalid port");
        } else throw std::invalid_argument("unknown option: " + k);
    }
    require(o.replay.empty() != o.endpoint.empty(), "specify exactly one of --endpoint or --replay");
    require(!o.calib.empty() && !o.profile.empty() && !o.workdir.empty(),
            "--calib, --profile and --workdir are required");
    require(o.replay.empty() || !o.output.empty(), "--replay requires --output");
    require(o.output.empty() || !fs::exists(o.output), "output already exists: " + o.output);
    return o;
}

// Same lifetime and current-entry model as art::TTreeProjectionProcessor.
// In this Artemis release Sync() returns false even on success. Check the
// number of synchronized histograms against the actual directory contents.
class Projection : public art::TTreeProjection {
    TTree tree_;
public:
    Projection(Row& row, const Profile& profile, const fs::path& base, const char* file,
               std::vector<TH1*>& histograms)
        : tree_(file, "GR online projection") {
        tree_.SetDirectory(nullptr);
        row.bind(tree_, profile, true);
        tree_.SetCircular(1);
        fBaseDir = base.c_str(); // hist/... includes are relative to the analysis work directory
        const auto path = base / file;
        require(LoadFile(path.c_str()), "cannot load " + path.string());
        Sync(&tree_);
        const auto before = histograms.size();
        for (int i = 0; i < fProjGroups->GetEntriesFast(); ++i) {
            auto* group = static_cast<art::TTreeProjGroup*>(fProjGroups->At(i));
            TIter next(group->GetDirectory()->GetList());
            while (auto* obj = next()) {
                if (auto* h = dynamic_cast<TH1*>(obj)) histograms.push_back(h);
            }
        }
        require(!fProjections.empty() && histograms.size() - before == fProjections.size(),
                "incomplete histogram initialization: " + path.string());
    }
    void fill() {
        tree_.GetEntry(1);
        Project();
    }
};

class Monitor {
    const gr::DetectorCalib& calib_;
    const double max_ssr_;
    Row row_;
    FillScratch scratch_;
    std::vector<TH1*> histograms_;
    Projection basic_, correlations_;
    std::array<TH1D*, 4> drift_{};
public:
    Long64_t count = 0;
    std::uint64_t run = 0;
    Monitor(const gr::CalibConfig& cfg, const Profile& profile, const fs::path& base)
        : calib_(cfg.calib), max_ssr_(cfg.pipeline_opts.track_max_ssr), row_(profile),
          basic_(row_, profile, base, "hist/gr/basic.hist.yaml", histograms_),
          correlations_(row_, profile, base, "hist/gr/correlations.hist.yaml", histograms_) {
        // TMWDCCalibrationProcessor::BeginOfRun uses five bins per ns, outside the YAML projections.
        TDirectory::TContext restore;
        auto* dir = gROOT->mkdir("MWDCCalibHists", "MWDC calibration");
        require(dir && dir->cd(), "cannot create MWDCCalibHists");
        const auto lo = calib_.vdc_dt_min_ns;
        const auto hi = calib_.vdc_dt_max_ns;
        require(hi - lo >= 0.2 && hi - lo <= 200000, "unsupported timing gate for MWDC calibration");
        for (std::size_t p = 0; p < drift_.size(); ++p) {
            const auto& name = profile.names[kHitSlot[p]];
            const auto title = name + ";#it{t}_{Leading};count";
            drift_[p] = new TH1D(name.c_str(), title.c_str(), static_cast<int>((hi - lo) * 5), lo, hi);
            histograms_.push_back(drift_[p]);
        }
        std::cerr << "E593 projections ready: " << histograms_.size() << " histograms\n";
    }
    void fill(gr::EventView ev) {
        const UInt_t saved = TProcessID::GetObjectCount();
        run = ev.run();
        fill_event(row_, scratch_, ev, ++count, true, max_ssr_, calib_);
        basic_.fill();
        correlations_.fill();
        for (const auto& hit : ev.plane_hits()) {
            if (hit.plane < drift_.size() && hit.dt_ns >= calib_.vdc_dt_min_ns &&
                hit.dt_ns <= calib_.vdc_dt_max_ns) drift_[hit.plane]->Fill(hit.dt_ns);
        }
        TProcessID::SetObjectCount(saved);
    }
    void clear() {
        for (auto* h : histograms_) h->Reset();
        std::cerr << "Histograms reset at event " << count << '\n';
    }
    void save(const std::string& name) {
        if (name.empty()) return;
        TDirectory::TContext restore;
        gr::AtomicOutputFile out(name, false, {});
        out.close_descriptor_keep_temp();
        TFile f(out.temp_path().c_str(), "RECREATE");
        require(!f.IsZombie(), "cannot create histogram file");
        for (auto* h : histograms_) {
            const char* group = h->GetDirectory()->GetName();
            auto* d = f.GetDirectory(group);
            if (!d) d = f.mkdir(group);
            require(d && d->WriteTObject(h) > 0, std::string("cannot save ") + h->GetName());
        }
        f.Close();
        require(!f.TestBit(TFile::kWriteError), "ROOT write failed");
        out.commit();
    }
};

// A saturated browser must not block ZeroMQ ingestion or cause unbounded buffering.
struct Pending {
    std::mutex lock;
    std::deque<gr::EventBatch> batches;
    std::atomic<std::uint64_t> dropped{0};
    void push(gr::EventBatch&& b) {
        std::lock_guard<std::mutex> guard(lock);
        if (batches.size() >= 16) {
            dropped += batches.front().num_events();
            batches.pop_front();
        }
        batches.emplace_back(std::move(b));
    }
    bool pop(gr::EventBatch& b) {
        std::lock_guard<std::mutex> guard(lock);
        if (batches.empty()) return false;
        b = std::move(batches.front());
        batches.pop_front();
        return true;
    }
};

void live(const Options& opt, const gr::CalibConfig& cfg, Monitor& monitor) {
    const auto engine = "http:" + std::to_string(opt.port) + "?loopback&ro";
    THttpServer server(engine.c_str());
    require(server.IsAnyEngine(), "THttpServer could not start");
    server.SetReadOnly(true);
    server.SetTimer(0);
    server.SetItemField("/", "_monitoring", "2000");
    server.RegisterCommand("/resetAllHistogram", "gSystem->Setenv(\"GR_DQM_RESET_REQUEST\",\"1\");");
    Pending pending;
    gr::OnlineDqmOptions opts;
    opts.zmq_endpoint = opt.endpoint;
    opts.enable_http = false;
    opts.calib = &cfg.calib;
    opts.pipeline_opts = cfg.pipeline_opts;
    opts.allow_run_mismatch = cfg.pipeline_opts.allow_run_mismatch;
    opts.on_decoded_batch = [&](gr::EventBatch&& batch) { pending.push(std::move(batch)); };
    std::signal(SIGINT, stop_handler);
    std::signal(SIGTERM, stop_handler);
    std::signal(SIGUSR1, clear_handler);
    gr::OnlineDqmSession session(opts);
    session.start();
    std::cerr << "JSROOT http://127.0.0.1:" << opt.port << "/  SUB " << opt.endpoint << std::endl;
    auto update = std::chrono::steady_clock::now();
    auto service = [&] {
        server.ProcessRequests();
        if (clear_requested || gSystem->Getenv("GR_DQM_RESET_REQUEST")) {
            gSystem->Unsetenv("GR_DQM_RESET_REQUEST");
            clear_requested = 0;
            monitor.clear();
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= update) {
            const auto s = session.snapshot();
            const auto msg = "run=" + std::to_string(monitor.run) + " events=" + std::to_string(monitor.count)
                + " stream_errors=" + std::to_string(s.stream_errors)
                + " dropped_messages=" + std::to_string(s.dqm_dropped_messages)
                + " dropped_events=" + std::to_string(pending.dropped.load());
            server.SetItemField("/", "_title", msg.c_str());
            update = now + std::chrono::seconds(1);
        }
    };
    gr::EventBatch batch;
    auto consume = [&] {
        if (!pending.pop(batch)) return false;
        for (std::size_t i = 0; i < batch.num_events(); ++i) {
            monitor.fill({batch, i, &cfg.calib});
            if (i % 64 == 63) service();
        }
        return true;
    };
    while (!stopping && !session.fatal_error()) {
        service();
        if (!consume()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    session.stop();
    while (consume()) {}
    const auto s = session.snapshot();
    std::cerr << "dropped_events=" << pending.dropped << " dropped_messages=" << s.dqm_dropped_messages
              << " stream_errors=" << s.stream_errors << '\n';
    if (const auto error = session.fatal_error()) throw std::runtime_error(*error);
}
} // namespace

int main(int argc, char** argv) try {
    const auto args = parse(argc, argv);
    gROOT->SetBatch(kTRUE);
    const Profile profile(args.profile.c_str());
    require(!profile.header.empty() && std::all_of(profile.names.begin(), profile.names.end(),
            [](const auto& s) { return !s.empty(); }), "use the full E593 37-branch profile");
    auto cfg = gr::load_calib(args.calib);
    require(cfg.calib.rf_enabled, "E593 histograms require RF");
    cfg.pipeline_opts.prune = {};
    Monitor monitor(cfg, profile, fs::absolute(args.workdir));
    if (args.replay.empty()) live(args, cfg, monitor);
    else {
        const auto result = gr::for_each_event(args.replay, cfg, [&](gr::EventView ev) { monitor.fill(ev); });
        require(!result.container.salvaged && result.container.index_complete, "incomplete input");
    }
    monitor.save(args.output);
    std::cout << "events=" << monitor.count << '\n';
    return 0;
} catch (const std::exception& e) {
    std::cerr << "gr-decode-artemis-online: " << e.what() << '\n';
    return 1;
}
