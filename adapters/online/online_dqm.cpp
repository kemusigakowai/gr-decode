#include "gr/endian.hpp"
#include "gr/online.hpp"
#include "gr/pipeline.hpp"
#include "gr/quality.hpp"
#include "gr/storage.hpp"

#include <zmq.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fstream>
#include <iomanip>
#include <memory>
#include <new>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace fs = std::filesystem;

namespace gr {
namespace {

constexpr std::uint64_t kRawCaptureMagic = magic64_le("GRRAW001");
constexpr std::uint64_t kMsgHeaderMagic = magic64_le("GRZMQM01");
constexpr std::uint64_t kMaxOnlineMultipartBytes = 64ULL * 1024 * 1024;
constexpr std::size_t kMaxOnlineMultipartParts = 4096;
constexpr int kHttpIoTimeoutMs = 2000;
constexpr int kHttpPollSliceMs = 50;

struct FdGuard {
    int fd{-1};
    explicit FdGuard(int f) noexcept : fd(f) {}
    ~FdGuard() {
        if (fd >= 0) ::close(fd);
    }
    FdGuard(const FdGuard&) = delete;
    FdGuard& operator=(const FdGuard&) = delete;
};

template <class T>
inline void put_le(std::uint8_t* dst, T value) noexcept {
    static_assert(std::is_unsigned_v<T>, "put_le requires an unsigned integer type");
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        dst[i] = static_cast<std::uint8_t>((value >> (8 * i)) & 0xffu);
    }
}

struct CaptureFile {
    static constexpr std::size_t kStageCap = 64u * 1024u;
    int fd{-1};
    int last_errno{0};
    std::unique_ptr<std::uint8_t[]> stage;
    std::size_t stage_len{0};

    CaptureFile() = default;
    ~CaptureFile() { (void)close(); }
    CaptureFile(const CaptureFile&) = delete;
    CaptureFile& operator=(const CaptureFile&) = delete;
    CaptureFile(CaptureFile&& o) noexcept
        : fd(o.fd), last_errno(o.last_errno), stage(std::move(o.stage)), stage_len(o.stage_len) {
        o.fd = -1;
        o.last_errno = 0;
        o.stage_len = 0;
    }
    CaptureFile& operator=(CaptureFile&& o) noexcept {
        if (this != &o) {
            (void)close();
            fd = o.fd;
            last_errno = o.last_errno;
            stage = std::move(o.stage);
            stage_len = o.stage_len;
            o.fd = -1;
            o.last_errno = 0;
            o.stage_len = 0;
        }
        return *this;
    }

    bool is_open() const noexcept { return fd >= 0; }

    bool write_all(const void* data, std::size_t n) noexcept {
        if (fd < 0) {
            last_errno = EBADF;
            return false;
        }
        const auto* p = static_cast<const std::uint8_t*>(data);
        std::size_t done = 0;
        while (done < n) {
            const ssize_t w = ::write(fd, p + done, n - done);
            if (w > 0) {
                done += static_cast<std::size_t>(w);
            } else if (w < 0 && errno == EINTR) {
                continue;
            } else {
                last_errno = (w < 0) ? errno : EIO;
                return false;
            }
        }
        return true;
    }

    bool flush() noexcept {
        if (stage_len == 0) return true;
        const std::size_t n = stage_len;
        stage_len = 0;
        return write_all(stage.get(), n);
    }

    bool append(const void* data, std::size_t n) noexcept {
        if (n == 0) return true;
        if (fd < 0) {
            last_errno = EBADF;
            return false;
        }
        if (!stage) {
            stage.reset(new (std::nothrow) std::uint8_t[kStageCap]);
            if (!stage) {
                return write_all(data, n);
            }
        }
        if (n > kStageCap) {
            if (!flush()) return false;
            return write_all(data, n);
        }
        if (stage_len + n > kStageCap) {
            if (!flush()) return false;
        }
        std::memcpy(stage.get() + stage_len, data, n);
        stage_len += n;
        return true;
    }

    bool close() noexcept {
        if (fd < 0) return true;
        const bool flushed = flush();
        const int flush_err = last_errno;
        const int cur = fd;
        fd = -1;
        stage_len = 0;
        if (::close(cur) != 0) {
            last_errno = flushed ? errno : flush_err;
            return false;
        }
        if (!flushed) {
            last_errno = flush_err;
            return false;
        }
        return true;
    }
};

std::uint64_t now_unix_ms() noexcept {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

struct MultipartMessage {
    bool discontinuity{false};
    std::uint64_t seq{0};
    std::uint64_t header_run{0};
    std::uint64_t recv_unix_ms{0};
    std::vector<std::vector<std::uint8_t>> parts;
};

std::string format_fem_hex(std::uint32_t fem_id) {
    std::ostringstream os;
    os << "0x" << std::hex << std::setw(8) << std::setfill('0') << fem_id;
    return os.str();
}

double logsumexp_vec(const std::vector<double>& u) noexcept {
    if (u.empty()) return -INFINITY;
    const double u_max = *std::max_element(u.begin(), u.end());
    if (!std::isfinite(u_max)) return u_max;
    double acc = 0.0;
    for (double v : u) acc += std::exp(v - u_max);
    return u_max + std::log(acc);
}

std::string format_metrics_json(const OnlineMetricsSnapshot& snap) {
    FocalSpectrumSummary fs = snap.focal_spectrum;
    if (fs.entries == 0 && snap.focal_x_spectrum.bins.size() >= snap.focal_x_spectrum.axis.nbins + 2) {
        bool any = false;
        for (std::size_t b = 1; b <= snap.focal_x_spectrum.axis.nbins; ++b) {
            if (snap.focal_x_spectrum.bins[b] > 0) {
                any = true;
                break;
            }
        }
        if (any) fs = evaluate_focal_x_spectrum(snap.focal_x_spectrum);
    }

    std::uint32_t xthx_max = 0;
    for (std::uint32_t v : snap.xthx_heatmap) {
        if (v > xthx_max) xthx_max = v;
    }

    std::ostringstream os;
    os << std::fixed << std::setprecision(4)
       << "{\"current_run\":" << snap.current_run
       << ",\"auto_reset_on_run_change\":" << (snap.auto_reset_on_run_change ? "true" : "false")
       << ",\"kev_per_mm\":" << snap.kev_per_mm
       << ",\"last_update_unix_ms\":" << snap.last_update_unix_ms
       << ",\"is_sampled_stream\":" << (snap.is_sampled_stream ? "true" : "false")
       << ",\"lifetime\":{\"messages\":" << snap.lifetime_messages
       << ",\"bytes\":" << snap.lifetime_bytes
       << ",\"raw_capture_messages\":" << snap.raw_capture_messages
       << ",\"raw_capture_bytes\":" << snap.raw_capture_bytes
       << ",\"raw_capture_write_errors\":" << snap.raw_capture_write_errors
       << ",\"capture_rotations\":" << snap.capture_rotations
       << ",\"capture_halted_low_disk\":" << snap.capture_halted_low_disk
       << ",\"free_disk_bytes\":" << snap.free_disk_bytes
       << ",\"stream_errors\":" << snap.stream_errors
       << ",\"sequence_gaps\":" << snap.sequence_gaps
       << ",\"dqm_dropped_messages\":" << snap.dqm_dropped_messages
       << ",\"reconnect_count\":" << snap.reconnect_count
       << ",\"events\":" << snap.lifetime_events
       << ",\"good_tracks\":" << snap.lifetime_good_tracks << "}"
       << ",\"display\":{\"events\":" << snap.display_events
       << ",\"event_rate_hz\":" << snap.event_rate_hz
       << ",\"missing_reference\":" << snap.display_missing_reference
       << ",\"unique_reference\":" << snap.display_unique_reference
       << ",\"ref_events\":" << snap.display_ref_events
       << ",\"good_tracks\":" << snap.display_good_tracks
       << ",\"tracked_reference_events\":" << snap.display_tracked_reference_events
       << ",\"track_efficiency\":" << snap.display_track_efficiency
       << ",\"plane_hits_ge3\":["
       << snap.display_plane_hits_ge3[0] << ',' << snap.display_plane_hits_ge3[1] << ','
       << snap.display_plane_hits_ge3[2] << ',' << snap.display_plane_hits_ge3[3]
       << "],\"plane_efficiency\":["
       << snap.display_plane_efficiency[0] << ',' << snap.display_plane_efficiency[1] << ','
       << snap.display_plane_efficiency[2] << ',' << snap.display_plane_efficiency[3]
       << "],\"fem_hit_occupancy\":[";
    for (std::size_t i = 0; i < snap.fem_hit_occupancy.size(); ++i) {
        if (i) os << ',';
        os << snap.fem_hit_occupancy[i];
    }
    os << "],\"drift_time_hist_15ns\":[";
    for (std::size_t i = 0; i < snap.drift_time_hist_15ns.size(); ++i) {
        if (i) os << ',';
        os << snap.drift_time_hist_15ns[i];
    }
    os << "]},\"focal_spectrum\":{\"entries\":" << fs.entries
       << ",\"fit_valid\":" << (fs.fit_valid ? "true" : "false")
       << ",\"peak_x_mm\":" << fs.peak_x_mm
       << ",\"sigma_mm\":" << fs.sigma_mm
       << ",\"fwhm_mm\":" << fs.fwhm_mm
       << ",\"height_counts_per_bin\":" << fs.height_counts_per_bin
       << ",\"x_min_mm\":" << fs.x_min_mm
       << ",\"x_max_mm\":" << fs.x_max_mm
       << ",\"zoom_x_min_mm\":" << fs.zoom_x_min_mm
       << ",\"zoom_bin_width_mm\":" << fs.zoom_bin_width_mm
       << ",\"full_bin_width_mm\":" << fs.full_bin_width_mm
       << ",\"zoom_bins\":[";
    for (std::size_t i = 0; i < fs.zoom_bins.size(); ++i) {
        if (i) os << ',';
        os << fs.zoom_bins[i];
    }
    os << "],\"full_bins_10mm\":[";
    for (std::size_t i = 0; i < fs.full_bins_10mm.size(); ++i) {
        if (i) os << ',';
        os << fs.full_bins_10mm[i];
    }
    os << "]},\"xthx_heatmap\":{\"nx\":" << OnlineMetricsSnapshot::kXThxNx
       << ",\"ny\":" << OnlineMetricsSnapshot::kXThxNy
       << ",\"x_min_mm\":" << snap.xthx_x_min_mm
       << ",\"x_max_mm\":" << snap.xthx_x_max_mm
       << ",\"thx_min_deg\":" << snap.xthx_thx_min_deg
       << ",\"thx_max_deg\":" << snap.xthx_thx_max_deg
       << ",\"max\":" << xthx_max
       << ",\"cells\":[";
    bool first_cell = true;
    for (std::size_t iy = 0; iy < OnlineMetricsSnapshot::kXThxNy; ++iy) {
        for (std::size_t ix = 0; ix < OnlineMetricsSnapshot::kXThxNx; ++ix) {
            const std::uint32_t c = snap.xthx_heatmap[iy * OnlineMetricsSnapshot::kXThxNx + ix];
            if (c == 0) continue;
            if (!first_cell) os << ',';
            first_cell = false;
            os << '[' << ix << ',' << iy << ',' << c << ']';
        }
    }
    os << "]},\"fem_ids\":[";
    for (std::size_t i = 0; i < snap.fem_ids.size(); ++i) {
        if (i) os << ',';
        os << '"' << snap.fem_ids[i] << '"';
    }
    os << "],\"drift_time_axis\":{\"t_min_ns\":" << snap.drift_t_min_ns
       << ",\"bin_width_ns\":" << snap.drift_bin_width_ns
       << ",\"num_bins\":" << snap.drift_num_bins
       << "},\"capture_segments\":[";
    for (std::size_t i = 0; i < snap.capture_segments_written.size(); ++i) {
        if (i) os << ',';
        os << '"' << snap.capture_segments_written[i] << '"';
    }
    os << "],\"warnings\":[";
    for (std::size_t i = 0; i < snap.active_warnings.size(); ++i) {
        if (i) os << ',';
        os << '"' << snap.active_warnings[i] << '"';
    }
    os << "]}";
    return os.str();
}

std::string dashboard_html() {
    return R"HTML(<!doctype html>
<html lang="ja"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>GR NestDAQ Online DQM (Read-Only)</title>
<style>
:root{--bg:#0b1120;--card:#1e293b;--border:#334155;--fg:#e2e8f0;--muted:#94a3b8;--ok:#10b981;--warn:#f59e0b;--err:#ef4444;--accent:#3b82f6}
*{box-sizing:border-box}
body{font-family:system-ui,-apple-system,sans-serif;background:var(--bg);color:var(--fg);margin:0;padding:1.25rem 1.75rem}
header{display:flex;flex-wrap:wrap;align-items:center;justify-content:space-between;gap:1rem;margin-bottom:1rem}
h1{font-size:1.3rem;margin:0}
.header-right{display:flex;flex-wrap:wrap;align-items:center;gap:.75rem}
.badge{padding:.3rem .75rem;border-radius:999px;font-size:.82rem;font-weight:700;letter-spacing:.04em}
.badge-live{background:rgba(16,185,129,.18);color:#34d399;border:1px solid #059669}
.badge-stale{background:rgba(245,158,11,.18);color:#fbbf24;border:1px solid #d97706}
.badge-disc{background:rgba(239,68,68,.2);color:#f87171;border:1px solid #dc2626}
button{background:var(--accent);color:#fff;border:0;padding:.45rem .9rem;border-radius:6px;font-weight:600;cursor:pointer;font-size:.84rem}
button:hover{filter:brightness(1.1)}
button.btn-sec{background:#334155;color:#e2e8f0}
button.btn-sec.active{background:var(--accent);color:#fff}
.toggle-lbl{display:inline-flex;align-items:center;gap:.4rem;font-size:.84rem;color:#cbd5e1;cursor:pointer;background:#0f172a;border:1px solid var(--border);padding:.36rem .7rem;border-radius:6px}
.warn{display:none;background:rgba(245,158,11,.16);border:1px solid var(--warn);color:#fde68a;padding:.75rem 1rem;border-radius:8px;margin-bottom:1rem;font-weight:600}
.warn.critical{background:rgba(239,68,68,.18);border-color:var(--err);color:#fecaca}
.kpis{display:grid;grid-template-columns:repeat(auto-fit,minmax(210px,1fr));gap:.85rem;margin-bottom:1rem}
.card{background:var(--card);border:1px solid var(--border);padding:1rem 1.2rem;border-radius:10px}
.kpi-label{font-size:.78rem;color:var(--muted);text-transform:uppercase;letter-spacing:.04em}
.kpi-val{font-size:1.65rem;font-weight:700;margin:.25rem 0}
.kpi-sub{font-size:.8rem;color:var(--muted)}
.focal-card{margin-bottom:1rem}
.focal-top{display:flex;flex-wrap:wrap;align-items:center;justify-content:space-between;gap:.75rem;margin-bottom:.85rem}
.focal-controls{display:flex;flex-wrap:wrap;align-items:center;gap:.6rem}
.focal-controls input[type=number]{width:84px;background:#0f172a;color:var(--fg);border:1px solid var(--border);border-radius:5px;padding:.3rem .45rem;font-weight:600;font-family:ui-monospace,monospace}
.res-strip{display:grid;grid-template-columns:repeat(auto-fit,minmax(145px,1fr));gap:.75rem;margin-bottom:.85rem}
.res-box{background:#0f172a;border:1px solid #263449;border-radius:8px;padding:.65rem .85rem}
.res-box .lbl{font-size:.74rem;color:var(--muted);text-transform:uppercase}
.res-box .val{font-size:1.45rem;font-weight:700;margin-top:.15rem;font-family:ui-monospace,monospace}
.res-box .val.highlight{color:#34d399}
.charts{display:grid;grid-template-columns:repeat(auto-fit,minmax(360px,1fr));gap:1rem;margin-bottom:1rem}
.card h2{font-size:.98rem;margin:0 0 .75rem 0;color:#cbd5e1}
.bar-row{display:grid;grid-template-columns:96px 1fr 64px;align-items:center;gap:.5rem;margin:.32rem 0;font-size:.8rem;font-family:ui-monospace,monospace}
.bar-track{background:#0f172a;height:14px;border-radius:4px;overflow:hidden}
.bar-fill{background:linear-gradient(90deg,#3b82f6,#38bdf8);height:100%;width:0%;transition:width .25s}
details.card{margin-top:.5rem}
summary{cursor:pointer;font-weight:600;color:var(--muted)}
pre{margin:.75rem 0 0 0;padding:.75rem;background:#0f172a;border-radius:6px;overflow:auto;font-size:.78rem;max-height:360px}
</style></head><body>
<header>
  <div>
    <h1>Grand Raiden NestDAQ Online Monitor <span style="color:var(--muted);font-weight:400;font-size:.9rem">(Read-Only DQM)</span></h1>
  </div>
  <div class="header-right">
    <span id="connBadge" class="badge badge-stale">CONNECTING</span>
    <label class="toggle-lbl" title="Run番号が変化したときに表示ヒストグラムを自動でクリアします">
      <input id="autoResetToggle" type="checkbox" checked onchange="toggleAutoReset(this.checked)">
      Run切替時に自動リセット
    </label>
    <button onclick="resetDisplay()">表示ヒストグラムのみリセット</button>
  </div>
</header>
<div id="warnBanner" class="warn"></div>
<section class="kpis">
  <div class="card">
    <div class="kpi-label">Event Rate</div>
    <div class="kpi-val" id="kpiRate">0.0 Hz</div>
    <div class="kpi-sub" id="kpiEvents">Display: 0 / Lifetime: 0</div>
  </div>
  <div class="card">
    <div class="kpi-label">Track Efficiency</div>
    <div class="kpi-val" id="kpiEff">0.0%</div>
    <div class="kpi-sub" id="kpiTracks">Tracked events: 0 / Unique Ref: 0</div>
  </div>
  <div class="card">
    <div class="kpi-label">Online Raw Capture (.grraw)</div>
    <div class="kpi-val" id="kpiCapture">0.0 MiB</div>
    <div class="kpi-sub" id="kpiDisk">Msgs: 0 | Rotations: 0 | Free: --</div>
  </div>
  <div class="card">
    <div class="kpi-label">Stream Integrity</div>
    <div class="kpi-val" id="kpiGaps">0 gaps</div>
    <div class="kpi-sub" id="kpiDrops">DQM drops: 0 | Write errors: 0</div>
  </div>
</section>
<section class="card focal-card">
  <div class="focal-top">
    <h2 style="margin:0">焦点面スペクトル focal_x（エネルギー分解能）</h2>
    <div class="focal-controls">
      <label style="font-size:.82rem;color:var(--muted)">換算係数 [keV/mm]:
        <input id="kevPerMm" type="number" step="0.1" min="0.1" value="34.6" oninput="userEditedKev=true;updateFocalView()">
      </label>
      <button id="btnZoom" class="btn-sec active" onclick="setFocalMode('zoom')">ピーク周辺 ±30 mm</button>
      <button id="btnFull" class="btn-sec" onclick="setFocalMode('full')">全範囲 -600..600 mm</button>
    </div>
  </div>
  <div class="res-strip">
    <div class="res-box"><div class="lbl">Current Run</div><div class="val" id="focRun">--</div></div>
    <div class="res-box"><div class="lbl">Spectrum Entries</div><div class="val" id="focEntries">0</div></div>
    <div class="res-box"><div class="lbl">Peak X [mm]</div><div class="val" id="focPeak">--</div></div>
    <div class="res-box"><div class="lbl">Sigma σ [mm]</div><div class="val" id="focSigma">--</div></div>
    <div class="res-box"><div class="lbl">FWHM [keV]</div><div class="val highlight" id="focFwhm">--</div></div>
  </div>
  <svg id="focalSvg" viewBox="0 0 860 245" width="100%" height="235" role="img" aria-label="Focal-Plane Spectrum focal_x"></svg>
</section>
<section class="charts">
  <div class="card">
    <h2>θx vs X [deg] (2D)</h2>
    <svg id="xthxSvg" viewBox="0 0 460 220" width="100%" height="210" role="img" aria-label="Focal-Plane θx vs X [deg] 2D Heatmap"></svg>
  </div>
  <div class="card">
    <h2>VDC 4-Plane Efficiency (hits &ge; 3)</h2>
    <div id="planeEffBars"></div>
  </div>
  <div class="card">
    <h2>FEM Hit Occupancy (AMANEQ Boards)</h2>
    <div id="femBars"></div>
  </div>
  <div class="card">
    <h2>VDC Drift Time Histogram dt [ns]</h2>
    <svg id="dtSvg" viewBox="0 0 460 220" width="100%" height="210" role="img" aria-label="Drift Time Histogram"></svg>
  </div>
</section>
<details class="card">
  <summary>Raw JSON Metrics (/api/metrics)</summary>
  <pre id="rawJson">Loading...</pre>
</details>
<script>
const WARN_LABELS={
  sampled_monitoring_stream:"サンプリング監視ストリーム（全イベント保証なし）",
  dqm_display_throttled:"DQM表示でキューあふれ（記録状況は別途確認）",
  stream_decode_error:"受信データの解析失敗（ストリームを再初期化）",
  input_sequence_gap_detected:"ZeroMQ シーケンス番号ギャップを検出",
  raw_capture_disk_write_error:"オンライン生キャプチャ (.grraw) ディスク書込エラー",
  raw_capture_halted_low_disk_space:"ディスク残量不足のため生キャプチャを安全停止中（DQM監視は継続）"
};
let focalMode="zoom";
let lastMetrics=null;
let userEditedKev=false;
function setFocalMode(mode){
  focalMode=mode;
  document.getElementById("btnZoom").className=(mode==="zoom")?"btn-sec active":"btn-sec";
  document.getElementById("btnFull").className=(mode==="full")?"btn-sec active":"btn-sec";
  updateFocalView();
}
function fmtBytes(b){
  if(!b||b<=0)return "0 B";
  if(b>1e15)return "N/A";
  const u=["B","KiB","MiB","GiB","TiB"];let i=0,v=b;
  while(v>=1024&&i<u.length-1){v/=1024;i++;}
  return v.toFixed(i===0?0:1)+" "+u[i];
}
function renderPlaneEff(eff,hits,refEvents){
  const el=document.getElementById("planeEffBars");
  const names=["X1","U1","X2","U2"];
  if(!refEvents||refEvents<=0){
    el.innerHTML=`<div style="color:var(--muted);font-size:.84rem">基準プラ同時計数イベント待ち（--calib 有効時に集計）</div>`;
    return;
  }
  let h="";
  for(let i=0;i<4;i++){
    const v=(eff&&eff[i])?eff[i]:0;
    const pct=(100*v).toFixed(1);
    const cnt=(hits&&hits[i])?hits[i]:0;
    const col=v>=0.95?"#10b981":(v>=0.80?"#f59e0b":"#ef4444");
    h+=`<div class="bar-row"><span>${names[i]}</span><div class="bar-track"><div class="bar-fill" style="width:${Math.min(100,100*v).toFixed(1)}%;background:${col}"></div></div><span style="text-align:right">${pct}%</span></div>`;
    h+=`<div style="font-size:.72rem;color:var(--muted);margin:-.15rem 0 .45rem 104px">${cnt} / ${refEvents} ref events</div>`;
  }
  el.innerHTML=h;
}
function heatColor(norm){
  const t=Math.max(0,Math.min(1,norm));
  if(t<0.33){const k=t/0.33;return `rgb(${Math.round(15+23*k)},${Math.round(35+110*k)},${Math.round(90+135*k)})`;}
  if(t<0.67){const k=(t-0.33)/0.34;return `rgb(${Math.round(38+160*k)},${Math.round(145+65*k)},${Math.round(225-115*k)})`;}
  const k=(t-0.67)/0.33;return `rgb(${Math.round(198+55*k)},${Math.round(210-120*k)},${Math.round(110-70*k)})`;
}
function renderXThxSvg(hm){
  const svg=document.getElementById("xthxSvg");
  const W=460,H=220,L=50,R=14,T=12,B=34,pw=W-L-R,ph=H-T-B;
  const nx=(hm&&hm.nx)||60,ny=(hm&&hm.ny)||40;
  const xMin=(hm&&typeof hm.x_min_mm==="number")?hm.x_min_mm:-600;
  const xMax=(hm&&typeof hm.x_max_mm==="number")?hm.x_max_mm:600;
  const thMin=(hm&&typeof hm.thx_min_deg==="number")?hm.thx_min_deg:-10;
  const thMax=(hm&&typeof hm.thx_max_deg==="number")?hm.thx_max_deg:10;
  const maxC=(hm&&hm.max)||0;
  const cells=(hm&&hm.cells)||[];
  let s=`<rect x="${L}" y="${T}" width="${pw}" height="${ph}" fill="#0f172a" stroke="#475569"/>`;
  if(maxC>0&&cells.length>0){
    const cw=pw/nx,ch=ph/ny,denom=Math.log1p(maxC);
    const dx=(xMax-xMin)/nx,dth=(thMax-thMin)/ny;
    for(const c of cells){
      const ix=c[0],iy=c[1],cnt=c[2];
      const rx=L+ix*cw,ry=T+ph-(iy+1)*ch;
      const col=heatColor(Math.log1p(cnt)/denom);
      const xc=(xMin+(ix+0.5)*dx).toFixed(0),thc=(thMin+(iy+0.5)*dth).toFixed(2);
      s+=`<rect x="${rx.toFixed(1)}" y="${ry.toFixed(1)}" width="${(cw+0.4).toFixed(1)}" height="${(ch+0.4).toFixed(1)}" fill="${col}"><title>X=${xc} mm, θx=${thc} deg: ${cnt}</title></rect>`;
    }
  }else{
    s+=`<text x="${L+pw/2}" y="${T+ph/2}" fill="#64748b" font-size="11" text-anchor="middle">No tracks yet</text>`;
  }
  for(let i=0;i<=4;i++){
    const f=i/4;
    const tx=L+f*pw,xv=xMin+f*(xMax-xMin);
    s+=`<text x="${tx.toFixed(1)}" y="${H-12}" fill="#94a3b8" font-size="10" text-anchor="middle">${xv.toFixed(0)}</text>`;
    const ty=T+ph-f*ph,thv=thMin+f*(thMax-thMin);
    s+=`<text x="${L-6}" y="${(ty+3).toFixed(1)}" fill="#94a3b8" font-size="10" text-anchor="end">${thv.toFixed(1)}°</text>`;
  }
  s+=`<text x="${L+pw}" y="${H-2}" fill="#64748b" font-size="9" text-anchor="end">X [mm]</text>`;
  svg.innerHTML=s;
}
function renderFemBars(ids,counts){
  const el=document.getElementById("femBars");
  if(!counts||counts.length===0){
    el.innerHTML=`<div style="color:var(--muted);font-size:.84rem">No FEM hits observed yet.</div>`;
    return;
  }
  const max=Math.max(1,...counts);
  let h="";
  for(let i=0;i<counts.length;i++){
    const lbl=(ids&&ids[i])?ids[i]:("slot "+i);
    const pct=(100*counts[i]/max).toFixed(1);
    h+=`<div class="bar-row"><span>${lbl}</span><div class="bar-track"><div class="bar-fill" style="width:${pct}%"></div></div><span style="text-align:right">${counts[i]}</span></div>`;
  }
  el.innerHTML=h;
}
function renderDtSvg(hist,axis){
  const svg=document.getElementById("dtSvg");
  const n=hist.length||20,max=Math.max(1,...hist);
  const tmin=axis?axis.t_min_ns:-250,bw=axis?axis.bin_width_ns:15;
  const W=460,H=220,L=42,R=14,T=14,B=34,pw=W-L-R,ph=H-T-B,cw=pw/n;
  let s=`<line x1="${L}" y1="${T+ph}" x2="${L+pw}" y2="${T+ph}" stroke="#475569"/>`;
  s+=`<line x1="${L}" y1="${T}" x2="${L}" y2="${T+ph}" stroke="#475569"/>`;
  s+=`<text x="${L-6}" y="${T+10}" fill="#94a3b8" font-size="10" text-anchor="end">${max}</text>`;
  for(let i=0;i<n;i++){
    const bh=(hist[i]/max)*ph;
    const x=L+i*cw+1.5,y=T+ph-bh;
    s+=`<rect x="${x.toFixed(1)}" y="${y.toFixed(1)}" width="${Math.max(1,cw-3).toFixed(1)}" height="${bh.toFixed(1)}" fill="#38bdf8" rx="2"><title>[${(tmin+i*bw).toFixed(1)}, ${(tmin+(i+1)*bw).toFixed(1)}) ns: ${hist[i]}</title></rect>`;
    if(i%4===0||i===n-1){
      const tx=L+i*cw;
      s+=`<text x="${tx.toFixed(1)}" y="${H-12}" fill="#94a3b8" font-size="10" text-anchor="middle">${(tmin+i*bw).toFixed(0)}</text>`;
    }
  }
  s+=`<text x="${L+pw}" y="${H-12}" fill="#94a3b8" font-size="10" text-anchor="end">${(tmin+n*bw).toFixed(0)} ns</text>`;
  svg.innerHTML=s;
}
function updateFocalView(){
  if(!lastMetrics)return;
  const fs=lastMetrics.focal_spectrum||{};
  const run=lastMetrics.current_run||0;
  document.getElementById("focRun").textContent=run>0?("#"+run):"--";
  document.getElementById("focEntries").textContent=(fs.entries||0).toLocaleString();
  const kevMm=parseFloat(document.getElementById("kevPerMm").value)||(lastMetrics.kev_per_mm||34.6);
  if(fs.fit_valid){
    document.getElementById("focPeak").textContent=fs.peak_x_mm.toFixed(2);
    document.getElementById("focSigma").textContent=fs.sigma_mm.toFixed(3);
    const fwhmKev=fs.fwhm_mm*kevMm;
    document.getElementById("focFwhm").textContent=fwhmKev.toFixed(1)+" keV";
  }else{
    document.getElementById("focPeak").textContent=(fs.entries>0)?fs.peak_x_mm.toFixed(1):"--";
    document.getElementById("focSigma").textContent="--";
    document.getElementById("focFwhm").textContent="--";
  }
  const svg=document.getElementById("focalSvg");
  const W=860,H=245,L=50,R=18,T=16,B=36,pw=W-L-R,ph=H-T-B;
  const isZoom=(focalMode==="zoom");
  const bins=isZoom?(fs.zoom_bins||[]):(fs.full_bins_10mm||[]);
  const n=bins.length||(isZoom?61:120);
  const fullMin=(typeof fs.x_min_mm==="number")?fs.x_min_mm:-600.0;
  const fullMax=(typeof fs.x_max_mm==="number")?fs.x_max_mm:600.0;
  const zBw=(typeof fs.zoom_bin_width_mm==="number"&&fs.zoom_bin_width_mm>0)?fs.zoom_bin_width_mm:1.0;
  const fBw=(typeof fs.full_bin_width_mm==="number"&&fs.full_bin_width_mm>0)?fs.full_bin_width_mm:((fullMax-fullMin)/120.0);
  document.getElementById("btnFull").textContent=`全範囲 ${fullMin.toFixed(0)}..${fullMax.toFixed(0)} mm`;
  const xMinEdge=isZoom?((fs.zoom_x_min_mm||0)-0.5*zBw):fullMin;
  const binW=isZoom?zBw:fBw;
  const xSpan=n*binW;
  let maxY=Math.max(1,...bins);
  if(isZoom&&fs.fit_valid&&fs.height_counts_per_bin>maxY)maxY=Math.ceil(fs.height_counts_per_bin*1.05);
  const xToPx=x=>L+((x-xMinEdge)/xSpan)*pw;
  const yToPx=y=>T+ph-(y/maxY)*ph;

  let s=`<line x1="${L}" y1="${T+ph}" x2="${L+pw}" y2="${T+ph}" stroke="#475569"/>`;
  s+=`<line x1="${L}" y1="${T}" x2="${L}" y2="${T+ph}" stroke="#475569"/>`;
  s+=`<text x="${L-6}" y="${T+10}" fill="#94a3b8" font-size="10" text-anchor="end">${maxY}</text>`;
  const cw=pw/n;
  for(let i=0;i<n;i++){
    const c=bins[i]||0;
    const bh=(c/maxY)*ph;
    const bx=L+i*cw+(isZoom?1.0:0.5),by=T+ph-bh;
    const xc=xMinEdge+(i+0.5)*binW;
    s+=`<rect x="${bx.toFixed(1)}" y="${by.toFixed(1)}" width="${Math.max(1,cw-(isZoom?2.0:1.0)).toFixed(1)}" height="${bh.toFixed(1)}" fill="#3b82f6" fill-opacity="0.82" rx="1.5"><title>X = ${xc.toFixed(1)} mm: ${c}</title></rect>`;
    const step=isZoom?10:12;
    if(i%step===0){
      const lx=xMinEdge+i*binW;
      s+=`<text x="${(L+i*cw).toFixed(1)}" y="${H-13}" fill="#94a3b8" font-size="10" text-anchor="middle">${lx.toFixed(0)}</text>`;
    }
  }
  s+=`<text x="${L+pw}" y="${H-13}" fill="#94a3b8" font-size="10" text-anchor="end">${(xMinEdge+xSpan).toFixed(0)} mm</text>`;

  if(fs.fit_valid){
    const px=xToPx(fs.peak_x_mm);
    if(px>=L&&px<=L+pw){
      s+=`<line x1="${px.toFixed(1)}" y1="${T}" x2="${px.toFixed(1)}" y2="${T+ph}" stroke="#34d399" stroke-dasharray="4,3" stroke-width="1.4"/>`;
    }
    if(isZoom&&fs.sigma_mm>0){
      const lo=Math.max(xMinEdge,fs.peak_x_mm-10.0),hi=Math.min(xMinEdge+xSpan,fs.peak_x_mm+10.0);
      let d="";
      const steps=80;
      for(let k=0;k<=steps;k++){
        const xv=lo+(hi-lo)*(k/steps);
        const yv=fs.height_counts_per_bin*Math.exp(-0.5*((xv-fs.peak_x_mm)/fs.sigma_mm)**2);
        d+=(k===0?"M":"L")+xToPx(xv).toFixed(1)+","+yToPx(yv).toFixed(1);
      }
      s+=`<path d="${d}" fill="none" stroke="#f59e0b" stroke-width="2.3"/>`;
    }
  }
  svg.innerHTML=s;
}
async function toggleAutoReset(enabled){
  await fetch("/api/auto-reset?enabled="+(enabled?"1":"0"),{method:"POST"});
  await load();
}
async function resetDisplay(){
  await fetch("/api/reset-display",{method:"POST"});
  await load();
}
async function load(){
  const badge=document.getElementById("connBadge");
  try{
    const r=await fetch("/api/metrics",{cache:"no-store"});
    if(!r.ok)throw new Error("HTTP "+r.status);
    const m=await r.json();
    lastMetrics=m;
    const age=Date.now()-(m.last_update_unix_ms||0);
    if(m.last_update_unix_ms>0&&age<5000){badge.className="badge badge-live";badge.textContent="LIVE";}
    else{badge.className="badge badge-stale";badge.textContent=m.last_update_unix_ms>0?"STALE (IDLE)":"WAITING STREAM";}

    if(typeof m.auto_reset_on_run_change==="boolean"){
      document.getElementById("autoResetToggle").checked=m.auto_reset_on_run_change;
    }
    if(!userEditedKev&&typeof m.kev_per_mm==="number"&&m.kev_per_mm>0){
      document.getElementById("kevPerMm").value=m.kev_per_mm;
    }

    const wb=document.getElementById("warnBanner");
    const ws=m.warnings||[];
    if(ws.length>0){
      wb.style.display="block";
      const crit=ws.some(w=>w.includes("error")||w.includes("low_disk")||w.includes("gap"));
      wb.className=crit?"warn critical":"warn";
      wb.textContent="⚠ "+ws.map(w=>WARN_LABELS[w]||w).join(" ／ ");
    }else{wb.style.display="none";}

    document.getElementById("kpiRate").textContent=(m.display.event_rate_hz||0).toFixed(1)+" Hz";
    document.getElementById("kpiEvents").textContent=`Display: ${m.display.events} / Lifetime: ${m.lifetime.events}`;
    document.getElementById("kpiEff").textContent=m.display.unique_reference?(100*m.display.track_efficiency).toFixed(1)+"%":"--";
    document.getElementById("kpiTracks").textContent=`Tracked events: ${m.display.tracked_reference_events} / Unique Ref: ${m.display.unique_reference}`;
    document.getElementById("kpiCapture").textContent=fmtBytes(m.lifetime.raw_capture_bytes||0);
    document.getElementById("kpiDisk").textContent=`Msgs: ${m.lifetime.raw_capture_messages} | Rot: ${m.lifetime.capture_rotations} | Free: ${fmtBytes(m.lifetime.free_disk_bytes)}`;
    document.getElementById("kpiGaps").textContent=`${m.lifetime.sequence_gaps} gaps`;
    document.getElementById("kpiDrops").textContent=`DQM drops: ${m.lifetime.dqm_dropped_messages} | Write errors: ${m.lifetime.raw_capture_write_errors}`;

    updateFocalView();
    renderXThxSvg(m.xthx_heatmap);
    renderPlaneEff(m.display.plane_efficiency||[],m.display.plane_hits_ge3||[],m.display.ref_events||0);
    renderFemBars(m.fem_ids,m.display.fem_hit_occupancy||[]);
    renderDtSvg(m.display.drift_time_hist_15ns||[],m.drift_time_axis);
    document.getElementById("rawJson").textContent=JSON.stringify(m,null,2);
  }catch(e){
    badge.className="badge badge-disc";
    badge.textContent="DISCONNECTED";
  }
}
setInterval(load,1000);load();
</script></body></html>)HTML";
}

} // namespace

FocalSpectrumSummary evaluate_focal_x_spectrum(const FocalSpectrum1D& spectrum,
                                               double half_width_mm) {
    FocalSpectrumSummary out{};
    if (!(std::isfinite(half_width_mm) && half_width_mm > 0.0)) {
        half_width_mm = 10.0;
    }

    const HistAxis& ax = spectrum.axis;
    const std::size_t nbins = ax.nbins;
    out.x_min_mm = ax.min;
    out.x_max_mm = ax.max;
    out.full_bin_width_mm = (ax.max > ax.min) ? (ax.max - ax.min) / 120.0 : 10.0;
    if (nbins == 0 || !(ax.max > ax.min) || spectrum.bins.size() < nbins + 2) {
        out.zoom_bin_width_mm = 1.0;
        out.zoom_x_min_mm = -30.5;
        return out;
    }

    const double bw = ax.bin_width();
    out.zoom_bin_width_mm = bw;

    std::size_t peak_bin = 1;
    std::int64_t max_cnt = -1;
    for (std::size_t b = 1; b <= nbins; ++b) {
        const std::int64_t c = std::max<std::int64_t>(0, spectrum.bins[b]);
        out.entries += static_cast<std::uint64_t>(c);
        const std::size_t fb = std::min<std::size_t>(119, ((b - 1) * 120) / nbins);
        out.full_bins_10mm[fb] += c;
        if (c > max_cnt) {
            max_cnt = c;
            peak_bin = b;
        }
    }

    auto bin_center = [&](std::size_t b1) noexcept {
        return ax.min + (static_cast<double>(b1) - 0.5) * bw;
    };

    if (out.entries == 0) {
        const double mid = 0.5 * (ax.min + ax.max);
        out.zoom_x_min_mm = mid - 30.5 * bw;
        return out;
    }

    const double peak_center = bin_center(peak_bin);
    out.peak_x_mm = peak_center;

    // 61-bin zoom window clamped inside in-range bins [1..nbins]
    const std::size_t zoom_span = std::min<std::size_t>(61, nbins);
    const std::size_t max_start = nbins - zoom_span + 1;
    const std::size_t zoom_start_bin =
        (peak_bin > 30) ? std::min<std::size_t>(peak_bin - 30, max_start) : 1;
    out.zoom_x_min_mm = bin_center(zoom_start_bin);
    for (std::size_t k = 0; k < zoom_span; ++k) {
        out.zoom_bins[k] = std::max<std::int64_t>(0, spectrum.bins[zoom_start_bin + k]);
    }

    // Binned Poisson-likelihood Gaussian fit on [peak_center - half_width_mm, peak_center + half_width_mm]
    const double low = peak_center - half_width_mm;
    const double high = peak_center + half_width_mm;
    if (low < ax.min || high > ax.max) {
        return out;
    }

    std::vector<double> xs;
    std::vector<double> ys;
    std::vector<double> ts;
    xs.reserve(32);
    ys.reserve(32);
    ts.reserve(32);

    std::size_t nonzero_bins = 0;
    double sum_y = 0.0;
    for (std::size_t b = 1; b <= nbins; ++b) {
        const double xc = bin_center(b);
        if (xc < low - 1e-12 || xc > high + 1e-12) continue;
        const double yc = static_cast<double>(std::max<std::int64_t>(0, spectrum.bins[b]));
        xs.push_back(xc);
        ys.push_back(yc);
        ts.push_back((xc - peak_center) / half_width_mm);
        if (yc > 0.0) ++nonzero_bins;
        sum_y += yc;
    }

    if (xs.size() < 4 || nonzero_bins < 3 || sum_y <= 0.0) {
        return out;
    }

    double obs1 = 0.0, obs2 = 0.0;
    for (std::size_t j = 0; j < xs.size(); ++j) {
        obs1 += ys[j] * ts[j];
        obs2 += ys[j] * ts[j] * ts[j];
    }
    const double t1_obs = obs1 / sum_y;
    const double t2_obs = obs2 / sum_y;
    const double var_obs = t2_obs - t1_obs * t1_obs;
    if (!(var_obs > 1e-6)) {
        return out;
    }

    double eta1 = t1_obs / var_obs;
    double eta2 = -0.5 / var_obs;
    if (!(eta2 < -1e-4)) eta2 = -0.5;

    const std::size_t m = xs.size();
    std::vector<double> u(m), w(m);
    bool converged = false;

    for (int iter = 0; iter < 50; ++iter) {
        for (std::size_t j = 0; j < m; ++j) {
            u[j] = eta1 * ts[j] + eta2 * (ts[j] * ts[j]);
        }
        const double lse = logsumexp_vec(u);
        if (!std::isfinite(lse)) break;

        double m1 = 0.0, m2 = 0.0, m3 = 0.0, m4 = 0.0;
        for (std::size_t j = 0; j < m; ++j) {
            w[j] = std::exp(u[j] - lse);
            const double t = ts[j];
            const double t2 = t * t;
            m1 += w[j] * t;
            m2 += w[j] * t2;
            m3 += w[j] * t2 * t;
            m4 += w[j] * t2 * t2;
        }

        const double g1 = obs1 - sum_y * m1;
        const double g2 = obs2 - sum_y * m2;
        if (std::max(std::abs(g1), std::abs(g2)) <= 1e-10 * std::max(1.0, sum_y)) {
            converged = true;
            break;
        }

        const double c11 = m2 - m1 * m1;
        const double c12 = m3 - m1 * m2;
        const double c22 = m4 - m2 * m2;
        const double det = c11 * c22 - c12 * c12;
        if (!(c11 > 0.0 && c22 > 0.0 && det > 1e-18)) break;

        const double d1 = (c22 * g1 - c12 * g2) / (sum_y * det);
        const double d2 = (-c12 * g1 + c11 * g2) / (sum_y * det);

        const double cur_ll = eta1 * obs1 + eta2 * obs2 - sum_y * lse;
        double step = 1.0;
        bool accepted = false;
        while (step >= 1.0 / 1024.0) {
            const double cand1 = eta1 + step * d1;
            const double cand2 = eta2 + step * d2;
            if (cand2 < -1e-6) {
                for (std::size_t j = 0; j < m; ++j) {
                    u[j] = cand1 * ts[j] + cand2 * (ts[j] * ts[j]);
                }
                const double cand_lse = logsumexp_vec(u);
                const double cand_ll = cand1 * obs1 + cand2 * obs2 - sum_y * cand_lse;
                if (std::isfinite(cand_ll) && cand_ll >= cur_ll - 1e-12) {
                    eta1 = cand1;
                    eta2 = cand2;
                    accepted = true;
                    break;
                }
            }
            step *= 0.5;
        }
        if (!accepted) break;
        if (std::max(std::abs(step * d1), std::abs(step * d2)) <= 1e-12) {
            converged = true;
            break;
        }
    }

    if (!converged || !(eta2 < -1e-6)) {
        return out;
    }

    const double sigma = half_width_mm / std::sqrt(-2.0 * eta2);
    const double center = peak_center - half_width_mm * (eta1 / (2.0 * eta2));
    if (!std::isfinite(sigma) || !std::isfinite(center) ||
        !(sigma >= 0.05 && sigma <= 5.0 * half_width_mm) ||
        !(center >= low && center <= high)) {
        return out;
    }

    for (std::size_t j = 0; j < m; ++j) {
        const double z = (xs[j] - center) / sigma;
        u[j] = -0.5 * z * z;
    }
    const double log_height = std::log(sum_y) - logsumexp_vec(u);
    const double height = std::exp(log_height);
    if (!std::isfinite(height)) {
        return out;
    }

    out.fit_valid = true;
    out.peak_x_mm = center;
    out.sigma_mm = sigma;
    out.fwhm_mm = 2.35 * sigma;
    out.height_counts_per_bin = height;
    return out;
}

struct OnlineDqmSession::Impl {
    OnlineDqmOptions opts;

    std::atomic<bool> stop_requested{false};
    std::atomic<bool> stream_eos{false};
    std::atomic<bool> worker_finished{false};

    void* zmq_ctx{nullptr};
    void* zmq_sock{nullptr};
    std::string actual_zmq_ep;
    int http_listen_fd{-1};

    mutable std::mutex queue_mtx;
    std::condition_variable queue_cv;
    std::deque<MultipartMessage> dqm_queue;

    mutable std::mutex metrics_mtx;
    OnlineMetricsSnapshot metrics{};
    std::vector<std::uint32_t> dynamic_fem_order; // aligns 1:1 with metrics.fem_ids & fem_hit_occupancy
    std::chrono::steady_clock::time_point display_start_time{std::chrono::steady_clock::now()};

    mutable std::mutex fatal_mtx;
    std::optional<std::string> fatal_err;

    CaptureFile initial_capture;
    std::uint64_t initial_capture_bytes{0};
    std::atomic<std::uint64_t> tmp_seq{0};

    std::thread recv_thread;
    std::thread dqm_thread;
    std::thread http_thread;

    void record_fatal_error(const std::string& msg) {
        std::lock_guard<std::mutex> lk(fatal_mtx);
        if (!fatal_err.has_value()) {
            fatal_err = msg;
        }
    }

    explicit Impl(OnlineDqmOptions o) : opts(std::move(o)) {
        metrics.is_sampled_stream = opts.is_sampled_stream;
        metrics.auto_reset_on_run_change = opts.auto_reset_on_run_change;
        if (opts.pipeline_opts.has_value()) {
            if (opts.pipeline_opts->kev_per_mm > 0.0) {
                metrics.kev_per_mm = opts.pipeline_opts->kev_per_mm;
            }
            metrics.focal_x_spectrum.reset(opts.pipeline_opts->hist.focal_x_mm);
            metrics.xthx_x_min_mm = opts.pipeline_opts->hist.focal_x_2d_mm.min;
            metrics.xthx_x_max_mm = opts.pipeline_opts->hist.focal_x_2d_mm.max;
            metrics.xthx_thx_min_deg = opts.pipeline_opts->hist.focal_thx_deg.min;
            metrics.xthx_thx_max_deg = opts.pipeline_opts->hist.focal_thx_deg.max;
        }
        if (opts.calib) {
            dynamic_fem_order.reserve(opts.calib->expected_fems.size());
            metrics.fem_ids.reserve(opts.calib->expected_fems.size());
            metrics.fem_hit_occupancy.assign(opts.calib->expected_fems.size(), 0);
            for (const auto& fem : opts.calib->expected_fems) {
                dynamic_fem_order.push_back(fem.fem_id);
                metrics.fem_ids.push_back(format_fem_hex(fem.fem_id));
            }
        }
        if (opts.calib && opts.calib->vdc_dt_max_ns > opts.calib->vdc_dt_min_ns) {
            metrics.drift_t_min_ns = opts.calib->vdc_dt_min_ns;
            metrics.drift_bin_width_ns =
                (opts.calib->vdc_dt_max_ns - opts.calib->vdc_dt_min_ns) /
                static_cast<double>(metrics.drift_num_bins);
        }
        if (!opts.raw_capture_output.empty()) {
            const auto fb = check_free_disk_bytes(opts.raw_capture_output);
            metrics.free_disk_bytes = (fb == UINT64_MAX) ? 0 : fb;
        }
    }

    std::size_t resolve_or_append_fem_slot_locked(std::uint32_t fem_id) {
        if (opts.calib) {
            const int slot = opts.calib->lookup_exact_fem_slot(fem_id);
            if (slot >= 0 && static_cast<std::size_t>(slot) < metrics.fem_hit_occupancy.size()) {
                return static_cast<std::size_t>(slot);
            }
        }
        for (std::size_t i = 0; i < dynamic_fem_order.size(); ++i) {
            if (dynamic_fem_order[i] == fem_id) return i;
        }
        const std::size_t new_slot = dynamic_fem_order.size();
        dynamic_fem_order.push_back(fem_id);
        metrics.fem_ids.push_back(format_fem_hex(fem_id));
        metrics.fem_hit_occupancy.push_back(0);
        return new_slot;
    }

    void reset_display_locked() {
        metrics.display_events = 0;
        metrics.event_rate_hz = 0.0;
        metrics.display_missing_reference = 0;
        metrics.display_unique_reference = 0;
        metrics.display_ref_events = 0;
        metrics.display_good_tracks = 0;
        metrics.display_tracked_reference_events = 0;
        metrics.display_track_efficiency = 0.0;
        metrics.display_plane_hits_ge3.fill(0);
        metrics.display_plane_efficiency.fill(0.0);
        std::fill(metrics.fem_hit_occupancy.begin(), metrics.fem_hit_occupancy.end(), 0);
        metrics.drift_time_hist_15ns.fill(0);
        metrics.focal_x_spectrum.zero();
        metrics.focal_spectrum = FocalSpectrumSummary{};
        metrics.xthx_heatmap.fill(0);
        display_start_time = std::chrono::steady_clock::now();
    }

    void update_warnings_locked() {
        metrics.active_warnings.clear();
        if (metrics.is_sampled_stream) metrics.active_warnings.push_back("sampled_monitoring_stream");
        if (metrics.dqm_dropped_messages > 0) metrics.active_warnings.push_back("dqm_display_throttled");
        if (metrics.stream_errors) metrics.active_warnings.push_back("stream_decode_error");
        if (metrics.sequence_gaps > 0) metrics.active_warnings.push_back("input_sequence_gap_detected");
        if (metrics.raw_capture_write_errors > 0) metrics.active_warnings.push_back("raw_capture_disk_write_error");
        if (metrics.capture_halted_low_disk > 0) metrics.active_warnings.push_back("raw_capture_halted_low_disk_space");
    }

    std::uint64_t check_free_disk_bytes(const fs::path& target) const {
        std::error_code ec;
        fs::path dir = target.parent_path();
        if (dir.empty()) dir = fs::current_path(ec);
        const auto sp = fs::space(dir, ec);
        if (ec) return UINT64_MAX;
        return static_cast<std::uint64_t>(sp.available);
    }

    fs::path format_capture_segment_path(std::size_t seg_idx, std::uint64_t run) const {
        if (seg_idx == 0) return opts.raw_capture_output;
        const fs::path dir = opts.raw_capture_output.parent_path();
        const std::string stem = opts.raw_capture_output.stem().string();
        std::string ext = opts.raw_capture_output.extension().string();
        if (ext.empty()) ext = ".grraw";
        std::ostringstream name;
        name << stem << ".run" << std::setw(6) << std::setfill('0') << run
             << ".part" << std::setw(4) << std::setfill('0') << seg_idx << ext;
        return dir.empty() ? fs::path(name.str()) : (dir / name.str());
    }

    bool open_capture_segment(CaptureFile& cap, const fs::path& seg_path,
                              std::uint64_t& cur_bytes, bool allow_overwrite,
                              std::string& err_out) {
        err_out.clear();
        if (!allow_overwrite) {
            std::error_code st_ec;
            const fs::file_status st = fs::symlink_status(seg_path, st_ec);
            if (fs::is_symlink(st)) {
                err_out = "refusing to write online raw capture through symbolic link: " + seg_path.string();
                return false;
            }
            if (st_ec && st_ec != std::errc::no_such_file_or_directory) {
                err_out = "cannot inspect online raw capture path '" + seg_path.string() + "': " + st_ec.message();
                return false;
            }
            if (fs::exists(st)) {
                err_out = "refusing to overwrite existing online raw capture: " + seg_path.string() +
                          " (pass --force to overwrite)";
                return false;
            }
        }
        if (opts.min_free_disk_bytes > 0 &&
            check_free_disk_bytes(seg_path) < opts.min_free_disk_bytes) {
            {
                std::lock_guard<std::mutex> mlk(metrics_mtx);
                metrics.capture_halted_low_disk += 1;
                update_warnings_locked();
            }
            err_out = "insufficient disk space for online raw capture: " + seg_path.string();
            return false;
        }
        if (!seg_path.parent_path().empty()) {
            std::error_code ec;
            fs::create_directories(seg_path.parent_path(), ec);
            if (ec) {
                {
                    std::lock_guard<std::mutex> mlk(metrics_mtx);
                    metrics.raw_capture_write_errors += 1;
                    update_warnings_locked();
                }
                err_out = "cannot create directory for online raw capture '" + seg_path.string() +
                          "': " + ec.message();
                return false;
            }
        }

        std::vector<std::uint8_t> fhdr;
        fhdr.reserve(16);
        append_le<std::uint64_t>(fhdr, kRawCaptureMagic);
        fhdr.push_back(opts.is_sampled_stream ? 1u : 0u);
        fhdr.resize(16, 0);

        if (!allow_overwrite) {
            const int fd = ::open(seg_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
            if (fd < 0) {
                const int err = errno;
                if (err == EEXIST) {
                    err_out = "refusing to overwrite existing online raw capture: " + seg_path.string() +
                              " (pass --force to overwrite)";
                } else if (err == ELOOP) {
                    err_out = "refusing to write online raw capture through symbolic link: " + seg_path.string();
                } else {
                    {
                        std::lock_guard<std::mutex> mlk(metrics_mtx);
                        metrics.raw_capture_write_errors += 1;
                        update_warnings_locked();
                    }
                    err_out = "cannot create online raw capture '" + seg_path.string() + "': " +
                              std::strerror(err);
                }
                return false;
            }
            cap.fd = fd;
            cap.last_errno = 0;
            if (!cap.write_all(fhdr.data(), fhdr.size())) {
                const int err = cap.last_errno;
                (void)cap.close();
                ::unlink(seg_path.c_str());
                {
                    std::lock_guard<std::mutex> mlk(metrics_mtx);
                    metrics.raw_capture_write_errors += 1;
                    update_warnings_locked();
                }
                err_out = "failed writing header to online raw capture '" + seg_path.string() + "': " +
                          std::strerror(err);
                return false;
            }
        } else {
            fs::path tmp_path;
            int fd = -1;
            int open_err = 0;
            for (int attempt = 0; attempt < 64; ++attempt) {
                const std::uint64_t id = ++tmp_seq;
                tmp_path = fs::path(seg_path.string() + ".tmp." + std::to_string(::getpid()) +
                                    "." + std::to_string(id));
                fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
                if (fd >= 0) break;
                open_err = errno;
                if (open_err != EEXIST) break;
            }
            if (fd < 0) {
                {
                    std::lock_guard<std::mutex> mlk(metrics_mtx);
                    metrics.raw_capture_write_errors += 1;
                    update_warnings_locked();
                }
                err_out = "cannot create staging file for online raw capture '" + seg_path.string() +
                          "': " + std::strerror(open_err);
                return false;
            }
            cap.fd = fd;
            cap.last_errno = 0;
            if (!cap.write_all(fhdr.data(), fhdr.size())) {
                const int err = cap.last_errno;
                (void)cap.close();
                ::unlink(tmp_path.c_str());
                {
                    std::lock_guard<std::mutex> mlk(metrics_mtx);
                    metrics.raw_capture_write_errors += 1;
                    update_warnings_locked();
                }
                err_out = "failed writing header to staging capture '" + tmp_path.string() + "': " +
                          std::strerror(err);
                return false;
            }
            if (::rename(tmp_path.c_str(), seg_path.c_str()) != 0) {
                const int err = errno;
                (void)cap.close();
                ::unlink(tmp_path.c_str());
                {
                    std::lock_guard<std::mutex> mlk(metrics_mtx);
                    metrics.raw_capture_write_errors += 1;
                    update_warnings_locked();
                }
                err_out = "failed committing online raw capture '" + seg_path.string() + "': " +
                          std::strerror(err);
                return false;
            }
        }

        cur_bytes = 16;
        {
            std::lock_guard<std::mutex> mlk(metrics_mtx);
            metrics.capture_segments_written.push_back(seg_path.string());
        }
        return true;
    }

    void run_receiver() {
        CaptureFile cap = std::move(initial_capture);
        std::size_t capture_segment_idx = 0;
        std::uint64_t current_capture_bytes = initial_capture_bytes;
        std::uint64_t current_capture_run = 0;
        bool capture_halted = false;

        constexpr std::uint64_t kDiskCheckBytesInterval = 16ull * 1024ull * 1024ull;
        constexpr auto kDiskCheckTimeInterval = std::chrono::milliseconds(500);
        std::uint64_t cached_avail_bytes = 0;
        std::uint64_t bytes_since_disk_check = 0;
        std::chrono::steady_clock::time_point last_disk_check_time{};
        bool disk_check_valid = false;
        auto refresh_free_disk = [&](std::chrono::steady_clock::time_point now) -> std::uint64_t {
            cached_avail_bytes = check_free_disk_bytes(opts.raw_capture_output);
            bytes_since_disk_check = 0;
            last_disk_check_time = now;
            disk_check_valid = true;
            return cached_avail_bytes;
        };
        if (!opts.raw_capture_output.empty()) {
            refresh_free_disk(std::chrono::steady_clock::now());
        }

        try {
            std::uint64_t expected_seq = 1;
            while (!stop_requested.load()) {
                zmq_pollitem_t item{zmq_sock, 0, ZMQ_POLLIN, 0};
                const int prc = zmq_poll(&item, 1, 50);
                if (prc < 0) {
                    const int err = zmq_errno();
                    if (err == EINTR) continue;
                    if (err == ETERM) break;
                    record_fatal_error(std::string("zmq_poll failed: ") + zmq_strerror(err));
                    stop_requested.store(true);
                    break;
                }
                if (prc == 0 || (item.revents & ZMQ_POLLIN) == 0) continue;

                std::vector<std::vector<std::uint8_t>> raw_parts;
                std::uint64_t total_msg_bytes = 0;
                bool discard_msg = false;
                bool fatal_recv = false;
                int more = 1;
                while (more) {
                    zmq_msg_t msg;
                    zmq_msg_init(&msg);
                    int r = -1;
                    for (;;) {
                        r = zmq_msg_recv(&msg, zmq_sock, 0);
                        if (r >= 0) break;
                        const int err = zmq_errno();
                        if (err == EINTR) {
                            if (stop_requested.load()) {
                                discard_msg = true;
                                break;
                            }
                            continue;
                        }
                        discard_msg = true;
                        if (err != ETERM) {
                            record_fatal_error(std::string("zmq_msg_recv failed: ") + zmq_strerror(err));
                            stop_requested.store(true);
                        }
                        fatal_recv = true;
                        break;
                    }
                    if (r < 0) {
                        zmq_msg_close(&msg);
                        break;
                    }

                    const std::size_t part_sz = zmq_msg_size(&msg);
                    if (!discard_msg) {
                        if (raw_parts.size() >= kMaxOnlineMultipartParts ||
                            part_sz > kMaxOnlineMultipartBytes ||
                            total_msg_bytes > kMaxOnlineMultipartBytes - part_sz) {
                            discard_msg = true;
                            std::vector<std::vector<std::uint8_t>>{}.swap(raw_parts);
                        } else {
                            const auto* ptr = static_cast<const std::uint8_t*>(zmq_msg_data(&msg));
                            raw_parts.emplace_back(ptr, ptr + part_sz);
                            total_msg_bytes += part_sz;
                        }
                    }
                    zmq_msg_close(&msg);

                    std::size_t more_sz = sizeof(more);
                    if (zmq_getsockopt(zmq_sock, ZMQ_RCVMORE, &more, &more_sz) != 0) {
                        const int err = zmq_errno();
                        discard_msg = true;
                        if (err != ETERM) {
                            record_fatal_error(std::string("zmq_getsockopt(ZMQ_RCVMORE) failed: ") +
                                               zmq_strerror(err));
                            stop_requested.store(true);
                        }
                        fatal_recv = true;
                        break;
                    }
                }
                if (fatal_recv) {
                    if (discard_msg) {
                        std::lock_guard<std::mutex> mlk(metrics_mtx);
                        metrics.stream_errors += 1;
                        update_warnings_locked();
                    }
                    break;
                }
                if (discard_msg) {
                    if (!stop_requested.load()) {
                        std::lock_guard<std::mutex> mlk(metrics_mtx);
                        metrics.stream_errors += 1;
                        update_warnings_locked();
                    }
                    continue;
                }
                if (raw_parts.empty()) continue;

                const std::uint64_t t_ms = now_unix_ms();
                std::uint64_t seq = 0;
                std::uint64_t run = 0;
                std::size_t first_payload_part = 0;

                if (raw_parts[0].size() == 24 && read_le<std::uint64_t>(raw_parts[0], 0) == kMsgHeaderMagic) {
                    seq = read_le<std::uint64_t>(raw_parts[0], 8);
                    run = read_le<std::uint64_t>(raw_parts[0], 16);
                    first_payload_part = 1;
                    if (run == 0xffffffffffffffffull) {
                        stream_eos.store(true);
                        queue_cv.notify_all();
                        break;
                    }
                }

                std::uint32_t gaps = 0;
                if (seq > 0) {
                    if (seq > expected_seq) gaps = static_cast<std::uint32_t>(seq - expected_seq);
                    expected_seq = seq + 1;
                }

                std::uint64_t msg_bytes = 0;
                for (std::size_t i = first_payload_part; i < raw_parts.size(); ++i) {
                    msg_bytes += raw_parts[i].size();
                }

                // 1. HIGHEST PRIORITY: Online raw capture write (.grraw)
                bool capture_ok = true;
                bool capture_wrote_this_msg = false;
                if (!opts.raw_capture_output.empty() && !capture_halted) {
                    const std::uint64_t nparts = raw_parts.size() - first_payload_part;
                    const std::uint64_t rec_bytes = 32ull + 4ull * nparts + msg_bytes;
                    const auto disk_now = std::chrono::steady_clock::now();
                    const bool need_disk_refresh =
                        !disk_check_valid ||
                        bytes_since_disk_check >= kDiskCheckBytesInterval ||
                        (disk_now - last_disk_check_time) >= kDiskCheckTimeInterval;
                    if (need_disk_refresh) {
                        refresh_free_disk(disk_now);
                    }
                    auto is_low_disk = [&](std::uint64_t avail_val) noexcept {
                        return opts.min_free_disk_bytes > 0 &&
                               (avail_val < opts.min_free_disk_bytes ||
                                avail_val - opts.min_free_disk_bytes < rec_bytes);
                    };
                    std::uint64_t avail = (opts.min_free_disk_bytes > 0) ? cached_avail_bytes : UINT64_MAX;
                    if (is_low_disk(avail) && !need_disk_refresh) {
                        // Always confirm with a real statvfs call before halting on low disk.
                        avail = refresh_free_disk(disk_now);
                    }

                    if (is_low_disk(avail)) {
                        if (cap.is_open() && !cap.close()) {
                            const int err = cap.last_errno;
                            {
                                std::lock_guard<std::mutex> mlk(metrics_mtx);
                                metrics.raw_capture_write_errors += 1;
                                update_warnings_locked();
                            }
                            record_fatal_error("raw capture close failed during low-disk halt: " +
                                               std::string(std::strerror(err)));
                        }
                        capture_halted = true;
                        {
                            std::lock_guard<std::mutex> mlk(metrics_mtx);
                            metrics.capture_halted_low_disk += 1;
                            update_warnings_locked();
                        }
                        record_fatal_error("raw capture halted: low disk space at '" +
                                           opts.raw_capture_output.string() + "'");
                        stop_requested.store(true);
                        break;
                    } else {
                        const bool run_changed =
                            opts.rotate_on_run_change && current_capture_run != 0 && run != 0 && run != current_capture_run;
                        const bool size_exceeded =
                            opts.max_capture_file_bytes > 0 && current_capture_bytes > 16 &&
                            (current_capture_bytes + rec_bytes > opts.max_capture_file_bytes);

                        if ((run_changed || size_exceeded) && cap.is_open()) {
                            if (!cap.close()) {
                                const int err = cap.last_errno;
                                capture_halted = true;
                                {
                                    std::lock_guard<std::mutex> mlk(metrics_mtx);
                                    metrics.raw_capture_write_errors += 1;
                                    update_warnings_locked();
                                }
                                record_fatal_error("raw capture close failed during rotation: " +
                                                   std::string(std::strerror(err)));
                                stop_requested.store(true);
                                break;
                            }
                            ++capture_segment_idx;
                            const fs::path next_path = format_capture_segment_path(capture_segment_idx, run);
                            std::string open_err;
                            if (open_capture_segment(cap, next_path, current_capture_bytes, false, open_err)) {
                                std::lock_guard<std::mutex> mlk(metrics_mtx);
                                metrics.capture_rotations += 1;
                            } else {
                                capture_halted = true;
                                record_fatal_error(open_err.empty()
                                                       ? ("failed opening rotated capture segment: " +
                                                          next_path.string())
                                                       : open_err);
                                stop_requested.store(true);
                                break;
                            }
                        }

                        if (cap.is_open() && !capture_halted) {
                            if (run != 0) current_capture_run = run;
                            std::array<std::uint8_t, 32> mhdr{};
                            put_le<std::uint64_t>(mhdr.data() + 0, t_ms);
                            put_le<std::uint64_t>(mhdr.data() + 8, seq);
                            put_le<std::uint64_t>(mhdr.data() + 16, run);
                            put_le<std::uint32_t>(mhdr.data() + 24, gaps);
                            put_le<std::uint32_t>(mhdr.data() + 28, static_cast<std::uint32_t>(nparts));
                            capture_ok = cap.append(mhdr.data(), mhdr.size());
                            for (std::size_t i = first_payload_part; capture_ok && i < raw_parts.size(); ++i) {
                                const std::uint32_t plen_val = static_cast<std::uint32_t>(raw_parts[i].size());
                                std::uint8_t pl[4];
                                put_le<std::uint32_t>(pl, plen_val);
                                capture_ok = cap.append(pl, sizeof(pl)) &&
                                             cap.append(raw_parts[i].data(), raw_parts[i].size());
                            }
                            if (capture_ok) {
                                capture_ok = cap.flush();
                            }
                            if (!capture_ok) {
                                const int err = cap.last_errno;
                                {
                                    std::lock_guard<std::mutex> mlk(metrics_mtx);
                                    metrics.raw_capture_write_errors += 1;
                                    update_warnings_locked();
                                }
                                record_fatal_error("raw capture write failed: " +
                                                   std::string(std::strerror(err)));
                                stop_requested.store(true);
                                break;
                            }
                            current_capture_bytes += rec_bytes;
                            bytes_since_disk_check += rec_bytes;
                            if (disk_check_valid && cached_avail_bytes != UINT64_MAX) {
                                cached_avail_bytes =
                                    (cached_avail_bytes > rec_bytes) ? (cached_avail_bytes - rec_bytes) : 0;
                            }
                            capture_wrote_this_msg = true;
                        }
                    }
                } else if (capture_halted) {
                    std::lock_guard<std::mutex> mlk(metrics_mtx);
                    metrics.capture_halted_low_disk += 1;
                    update_warnings_locked();
                }

                // 2. Non-blocking push to bounded DQM queue (drop-oldest on backpressure)
                MultipartMessage m{};
                m.discontinuity = (gaps != 0);
                m.seq = seq;
                m.header_run = run;
                m.recv_unix_ms = t_ms;
                for (std::size_t i = first_payload_part; i < raw_parts.size(); ++i) {
                    m.parts.push_back(std::move(raw_parts[i]));
                }

                bool dropped_dqm = false;
                {
                    std::lock_guard<std::mutex> qlk(queue_mtx);
                    if (!dqm_queue.empty() && dqm_queue.size() >= opts.max_dqm_queue_messages) {
                        dqm_queue.pop_front();
                        if (dqm_queue.empty()) m.discontinuity = true;
                        else dqm_queue.front().discontinuity = true;
                        dropped_dqm = true;
                    }
                    dqm_queue.push_back(std::move(m));
                }
                queue_cv.notify_one();

                {
                    std::lock_guard<std::mutex> mlk(metrics_mtx);
                    metrics.last_update_unix_ms = t_ms;
                    metrics.lifetime_messages += 1;
                    metrics.lifetime_bytes += msg_bytes;
                    if (run != 0 && metrics.current_run == 0) {
                        metrics.current_run = run;
                    }
                    if (capture_wrote_this_msg) {
                        metrics.raw_capture_messages += 1;
                        metrics.raw_capture_bytes +=
                            32ull + 4ull * (raw_parts.size() - first_payload_part) + msg_bytes;
                    }
                    if (!opts.raw_capture_output.empty() && disk_check_valid) {
                        metrics.free_disk_bytes = (cached_avail_bytes == UINT64_MAX) ? 0 : cached_avail_bytes;
                    }
                    metrics.sequence_gaps += gaps;
                    if (dropped_dqm) metrics.dqm_dropped_messages += 1;
                    update_warnings_locked();
                }
            }
        } catch (const std::exception& ex) {
            {
                std::lock_guard<std::mutex> mlk(metrics_mtx);
                metrics.raw_capture_write_errors += 1;
                update_warnings_locked();
            }
            record_fatal_error(std::string("online receiver failed: ") + ex.what());
            stop_requested.store(true);
        } catch (...) {
            {
                std::lock_guard<std::mutex> mlk(metrics_mtx);
                metrics.raw_capture_write_errors += 1;
                update_warnings_locked();
            }
            record_fatal_error("online receiver failed with unknown exception");
            stop_requested.store(true);
        }
        if (cap.is_open() && !cap.close()) {
            const int err = cap.last_errno;
            {
                std::lock_guard<std::mutex> mlk(metrics_mtx);
                metrics.raw_capture_write_errors += 1;
                update_warnings_locked();
            }
            record_fatal_error("raw capture close failed: " + std::string(std::strerror(err)));
            stop_requested.store(true);
        }
        stream_eos.store(true);
        queue_cv.notify_all();
    }

    void run_dqm_worker() {
        EventBuilderOptions bopts{};
        bopts.reader.envelope = EnvelopePolicy::RawFramesNoEnvelope;
        bopts.reader.allow_unknown_sized_records = true;
        if (opts.calib) {
            bopts.before_ticks_4ns = opts.calib->slicer_before_ticks;
            bopts.after_ticks_4ns = opts.calib->slicer_after_ticks;
            bopts.full_hw_trigger = opts.calib->full_hw_trigger;
            bopts.hbf_order = opts.calib->hbf_order;
            bopts.full_hbf = opts.calib->full_hbf;
            bopts.calib = opts.calib;
        }
        PipelineOptions popts = opts.pipeline_opts.value_or(PipelineOptions{});
        popts.allow_run_mismatch = opts.allow_run_mismatch;

        EventBatch batch;
        EventBuilder builder(bopts);
        std::optional<GrPipelineSession> pipeline_session;
        std::uint64_t prev_no_ref = 0;
        std::uint64_t prev_unique_ref = 0;
        std::vector<std::int64_t> prev_focal_bins;
        std::uint64_t run = 0;

        auto reset_pipeline_session = [&]() {
            pipeline_session.reset();
            prev_no_ref = 0;
            prev_unique_ref = 0;
            prev_focal_bins.clear();
        };

        auto publish = [&](std::uint64_t obs_run) {
            if (obs_run != 0) {
                batch.provenance.run = obs_run;
                for (auto& r : batch.run) {
                    if (r == 0) r = obs_run;
                }
            }

            std::uint64_t batch_no_ref = 0;
            std::uint64_t batch_unique_ref = 0;
            bool has_pipeline_session = false;
            if (opts.calib && batch.num_events() > 0) {
                if (!pipeline_session.has_value()) {
                    pipeline_session.emplace(*opts.calib, popts);
                }
                pipeline_session->process_batch(batch);
                has_pipeline_session = true;
                const auto& cur_stats = pipeline_session->provenance().stats;
                batch_no_ref = cur_stats.no_reference_events - prev_no_ref;
                batch_unique_ref = cur_stats.unique_reference_events - prev_unique_ref;
                prev_no_ref = cur_stats.no_reference_events;
                prev_unique_ref = cur_stats.unique_reference_events;
            }

            std::unique_lock<std::mutex> mlk(metrics_mtx);
            if (obs_run != 0) {
                if (metrics.current_run != 0 && obs_run != metrics.current_run &&
                    metrics.auto_reset_on_run_change) {
                    reset_display_locked();
                }
                metrics.current_run = obs_run;
            }

            if (batch.num_events() > 0) {
                metrics.lifetime_events += batch.num_events();
                metrics.display_events += batch.num_events();
                metrics.display_missing_reference += batch_no_ref;
                metrics.display_unique_reference += batch_unique_ref;

                const double x_span = metrics.xthx_x_max_mm - metrics.xthx_x_min_mm;
                const double th_span = metrics.xthx_thx_max_deg - metrics.xthx_thx_min_deg;
                std::uint64_t batch_good_tracks = 0;

                for (std::size_t ev = 0; ev < batch.num_events(); ++ev) {
                    const Track* best = select_best_track(batch.event_tracks(ev));
                    if (!best) continue;
                    ++batch_good_tracks;
                    if (batch.reference_count[ev] == 1) {
                        metrics.display_tracked_reference_events += 1;
                    }
                    const double thx = best->thx_deg();
                    if (x_span > 0.0 && th_span > 0.0 &&
                        best->x_mm >= metrics.xthx_x_min_mm && best->x_mm < metrics.xthx_x_max_mm &&
                        thx >= metrics.xthx_thx_min_deg && thx < metrics.xthx_thx_max_deg) {
                        const auto ix = std::min<std::size_t>(
                            OnlineMetricsSnapshot::kXThxNx - 1,
                            static_cast<std::size_t>((best->x_mm - metrics.xthx_x_min_mm) / x_span *
                                                     static_cast<double>(OnlineMetricsSnapshot::kXThxNx)));
                        const auto iy = std::min<std::size_t>(
                            OnlineMetricsSnapshot::kXThxNy - 1,
                            static_cast<std::size_t>((thx - metrics.xthx_thx_min_deg) / th_span *
                                                     static_cast<double>(OnlineMetricsSnapshot::kXThxNy)));
                        metrics.xthx_heatmap[iy * OnlineMetricsSnapshot::kXThxNx + ix] += 1;
                    }
                }
                metrics.lifetime_good_tracks += batch_good_tracks;
                metrics.display_good_tracks += batch_good_tracks;

                if (metrics.display_unique_reference > 0) {
                    metrics.display_track_efficiency =
                        static_cast<double>(metrics.display_tracked_reference_events) /
                        static_cast<double>(metrics.display_unique_reference);
                } else {
                    metrics.display_track_efficiency = 0.0;
                }
                const double elapsed_s = std::max(
                    1e-3,
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - display_start_time).count());
                metrics.event_rate_hz = static_cast<double>(metrics.display_events) / elapsed_s;

                if (!opts.calib) {
                    for (const auto& brd : batch.boards) {
                        (void)resolve_or_append_fem_slot_locked(brd.fem_id);
                    }
                }
                for (const auto& rh : batch.raw_hits) {
                    const std::size_t slot = resolve_or_append_fem_slot_locked(rh.fem_id);
                    metrics.fem_hit_occupancy[slot] += 1;
                }

                if (opts.calib) {
                    for (std::size_t ev = 0; ev < batch.num_events(); ++ev) {
                        if (batch.reference_count[ev] != 1) continue;
                        ++metrics.display_ref_events;
                        const auto passed = planes_with_three_wires(batch.event_plane_hits(ev));
                        for (std::size_t p = 0; p < 4; ++p) {
                            metrics.display_plane_hits_ge3[p] += passed[p];
                        }
                    }
                    if (metrics.display_ref_events > 0) {
                        for (std::size_t p = 0; p < 4; ++p) {
                            metrics.display_plane_efficiency[p] =
                                static_cast<double>(metrics.display_plane_hits_ge3[p]) /
                                static_cast<double>(metrics.display_ref_events);
                        }
                    }
                }

                const double dt_min = metrics.drift_t_min_ns;
                const double dt_bw = metrics.drift_bin_width_ns;
                const double dt_max = dt_min + dt_bw * static_cast<double>(metrics.drift_num_bins);
                if (dt_bw > 0.0) {
                    for (const auto& ph : batch.plane_hits) {
                        if (ph.dt_ns >= dt_min && ph.dt_ns < dt_max) {
                            const auto b = std::min<std::size_t>(
                                metrics.drift_num_bins - 1,
                                static_cast<std::size_t>((ph.dt_ns - dt_min) / dt_bw));
                            metrics.drift_time_hist_15ns[b] += 1;
                        }
                    }
                }
                if (has_pipeline_session) {
                    const auto& cur_spec = pipeline_session->focal_x_spectrum();
                    if (metrics.focal_x_spectrum.bins.size() != cur_spec.bins.size()) {
                        metrics.focal_x_spectrum.reset(cur_spec.axis);
                    }
                    if (prev_focal_bins.size() != cur_spec.bins.size()) {
                        prev_focal_bins.assign(cur_spec.bins.size(), 0);
                    }
                    for (std::size_t i = 0; i < cur_spec.bins.size(); ++i) {
                        const std::int64_t delta = cur_spec.bins[i] - prev_focal_bins[i];
                        if (delta != 0) {
                            metrics.focal_x_spectrum.bins[i] += delta;
                            prev_focal_bins[i] = cur_spec.bins[i];
                        }
                    }
                }
            }
            mlk.unlock();
            if (opts.on_decoded_batch && batch.num_events()) {
                opts.on_decoded_batch(std::move(batch));
                batch = EventBatch{};
            }
        };

        auto report_error = [&]() {
            std::lock_guard<std::mutex> lock(metrics_mtx);
            ++metrics.stream_errors;
            update_warnings_locked();
        };
        auto finish_stream = [&]() {
            try {
                batch.clear_keep_capacity();
                builder.finish(batch);
                if (batch.num_events()) publish(run ? run : batch.provenance.run);
            } catch (const std::exception&) {
                report_error();
            }
            builder.reset();
            batch.provenance = {};
            reset_pipeline_session();
        };

        while (true) {
            MultipartMessage msg;
            {
                std::unique_lock<std::mutex> qlk(queue_mtx);
                queue_cv.wait_for(qlk, std::chrono::milliseconds(50), [&]() {
                    return !dqm_queue.empty() || stream_eos.load();
                });
                if (dqm_queue.empty()) {
                    if (stream_eos.load()) break;
                    continue;
                }
                msg = std::move(dqm_queue.front());
                dqm_queue.pop_front();
            }

            if (msg.discontinuity || (run && msg.header_run && msg.header_run != run)) {
                finish_stream();
            }
            if (msg.header_run) run = msg.header_run;
            try {
                batch.clear_keep_capacity();
                for (const auto& part : msg.parts) builder.feed_bytes(part, batch);
                publish(run ? run : batch.provenance.run);
            } catch (const std::exception&) {
                report_error();
                builder.reset();
                batch.provenance = {};
                reset_pipeline_session();
            }
        }
        finish_stream();
        worker_finished.store(true);
    }

    void run_http(OnlineDqmSession* owner) {
        try {
            while (!stop_requested.load()) {
                pollfd pfd{http_listen_fd, POLLIN, 0};
                if (::poll(&pfd, 1, 50) <= 0 || (pfd.revents & POLLIN) == 0) continue;
                sockaddr_in cli{};
                socklen_t clen = sizeof(cli);
                const int cfd = ::accept(http_listen_fd, reinterpret_cast<sockaddr*>(&cli), &clen);
                if (cfd < 0) continue;
                FdGuard cfd_guard(cfd);

                char req_buf[2048]{};
                ssize_t n = 0;
                const auto read_deadline =
                    std::chrono::steady_clock::now() + std::chrono::milliseconds(kHttpIoTimeoutMs);
                while (!stop_requested.load()) {
                    pollfd cpfd{cfd, POLLIN, 0};
                    const int rprc = ::poll(&cpfd, 1, kHttpPollSliceMs);
                    if (rprc < 0) {
                        if (errno == EINTR) continue;
                        break;
                    }
                    if (rprc == 0) {
                        if (std::chrono::steady_clock::now() >= read_deadline) break;
                        continue;
                    }
                    if ((cpfd.revents & POLLIN) == 0) break;
                    n = ::recv(cfd, req_buf, sizeof(req_buf) - 1, MSG_DONTWAIT);
                    if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
                        if (std::chrono::steady_clock::now() >= read_deadline) break;
                        continue;
                    }
                    break;
                }
                if (n > 0 && !stop_requested.load()) {
                    std::istringstream iss(std::string(req_buf, static_cast<std::size_t>(n)));
                    std::string method, path;
                    iss >> method >> path;

                    std::string content_type = "application/json; charset=utf-8";
                    std::string body;
                    int status = 200;

                    if (method == "GET" && path == "/api/metrics") {
                        body = format_metrics_json(owner->snapshot());
                    } else if (method == "POST" && path == "/api/reset-display") {
                        owner->reset_display_histograms();
                        body = "{\"reset_display\":true}";
                    } else if (method == "POST" && path.rfind("/api/auto-reset", 0) == 0) {
                        bool next_val = !owner->auto_reset_on_run_change();
                        const auto qpos = path.find("enabled=");
                        if (qpos != std::string::npos) {
                            const std::string v = path.substr(qpos + 8);
                            next_val = (v == "1" || v == "true" || v == "on");
                        }
                        owner->set_auto_reset_on_run_change(next_val);
                        body = std::string("{\"auto_reset_on_run_change\":") +
                               (next_val ? "true}" : "false}");
                    } else if (method == "GET" && (path == "/" || path == "/index.html")) {
                        content_type = "text/html; charset=utf-8";
                        body = dashboard_html();
                    } else {
                        status = 404;
                        body = "{\"error\":\"not_found\"}";
                    }

                    std::ostringstream resp;
                    resp << "HTTP/1.1 " << status << (status == 200 ? " OK" : " Not Found") << "\r\n"
                         << "Content-Type: " << content_type << "\r\n"
                         << "Content-Length: " << body.size() << "\r\n"
                         << "Connection: close\r\n\r\n"
                         << body;
                    const std::string rstr = resp.str();
                    const char* data = rstr.data();
                    std::size_t remaining = rstr.size();
                    const auto send_deadline =
                        std::chrono::steady_clock::now() + std::chrono::milliseconds(kHttpIoTimeoutMs);
                    while (remaining > 0 && !stop_requested.load()) {
                        pollfd wpfd{cfd, POLLOUT, 0};
                        const int wprc = ::poll(&wpfd, 1, kHttpPollSliceMs);
                        if (wprc < 0) {
                            if (errno == EINTR) continue;
                            break;
                        }
                        if (wprc == 0) {
                            if (std::chrono::steady_clock::now() >= send_deadline) break;
                            continue;
                        }
                        if (wpfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
                        const ssize_t sent = ::send(cfd, data, remaining, MSG_NOSIGNAL);
                        if (sent > 0) {
                            data += sent;
                            remaining -= static_cast<std::size_t>(sent);
                        } else if (sent < 0 &&
                                   (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
                            if (std::chrono::steady_clock::now() >= send_deadline) break;
                            continue;
                        } else {
                            break;
                        }
                    }
                }
            }
        } catch (...) {
        }
    }
};

OnlineDqmSession::OnlineDqmSession(OnlineDqmOptions opts)
    : impl_(new Impl(std::move(opts))) {}

OnlineDqmSession::~OnlineDqmSession() {
    stop();
    delete impl_;
}

void OnlineDqmSession::start() {
    bool created_exclusive_capture = false;
    auto cleanup_on_start_error = [&]() {
        if (impl_->initial_capture.is_open()) {
            (void)impl_->initial_capture.close();
            if (created_exclusive_capture) {
                std::error_code ec;
                fs::remove(impl_->opts.raw_capture_output, ec);
            }
        }
        if (impl_->http_listen_fd >= 0) {
            ::close(impl_->http_listen_fd);
            impl_->http_listen_fd = -1;
        }
        if (impl_->zmq_sock) {
            zmq_close(impl_->zmq_sock);
            impl_->zmq_sock = nullptr;
        }
        if (impl_->zmq_ctx) {
            zmq_ctx_term(impl_->zmq_ctx);
            impl_->zmq_ctx = nullptr;
        }
    };

    try {
        impl_->zmq_ctx = zmq_ctx_new();
        if (!impl_->zmq_ctx) throw std::runtime_error("zmq_ctx_new failed");
        const int stype = (impl_->opts.pattern == ZmqPattern::PushPull) ? ZMQ_PULL : ZMQ_SUB;
        impl_->zmq_sock = zmq_socket(impl_->zmq_ctx, stype);
        if (!impl_->zmq_sock) throw std::runtime_error("zmq_socket failed");

        const int hwm = 65536;
        zmq_setsockopt(impl_->zmq_sock, ZMQ_RCVHWM, &hwm, sizeof(hwm));
        if (stype == ZMQ_SUB) {
            zmq_setsockopt(impl_->zmq_sock, ZMQ_SUBSCRIBE, "", 0);
        }

        if (impl_->opts.zmq_bind) {
            if (zmq_bind(impl_->zmq_sock, impl_->opts.zmq_endpoint.c_str()) != 0) {
                throw std::runtime_error("zmq_bind failed on " + impl_->opts.zmq_endpoint);
            }
            char actual[256]{};
            std::size_t alen = sizeof(actual);
            zmq_getsockopt(impl_->zmq_sock, ZMQ_LAST_ENDPOINT, actual, &alen);
            impl_->actual_zmq_ep = actual;
        } else {
            if (zmq_connect(impl_->zmq_sock, impl_->opts.zmq_endpoint.c_str()) != 0) {
                throw std::runtime_error("zmq_connect failed on " + impl_->opts.zmq_endpoint);
            }
            impl_->actual_zmq_ep = impl_->opts.zmq_endpoint;
        }

        if (impl_->opts.enable_http) {
            impl_->http_listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
            if (impl_->http_listen_fd < 0) throw std::runtime_error("HTTP socket() failed");
            const int one = 1;
            ::setsockopt(impl_->http_listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = htons(impl_->opts.http_port);
            if (::bind(impl_->http_listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
                ::listen(impl_->http_listen_fd, 16) != 0) {
                throw std::runtime_error("HTTP bind/listen failed");
            }
            socklen_t alen = sizeof(addr);
            ::getsockname(impl_->http_listen_fd, reinterpret_cast<sockaddr*>(&addr), &alen);
            actual_http_port_.store(ntohs(addr.sin_port));
        }

        if (!impl_->opts.raw_capture_output.empty()) {
            std::string open_err;
            if (!impl_->open_capture_segment(impl_->initial_capture,
                                             impl_->opts.raw_capture_output,
                                             impl_->initial_capture_bytes,
                                             impl_->opts.allow_overwrite,
                                             open_err)) {
                impl_->record_fatal_error(open_err);
                throw std::runtime_error(open_err);
            }
            created_exclusive_capture = !impl_->opts.allow_overwrite;
            std::lock_guard<std::mutex> mlk(impl_->metrics_mtx);
            impl_->metrics.raw_capture_bytes = impl_->initial_capture_bytes;
        }
    } catch (...) {
        cleanup_on_start_error();
        throw;
    }

    try {
        if (impl_->opts.enable_http) {
            impl_->http_thread = std::thread([this]() { impl_->run_http(this); });
        }
        impl_->recv_thread = std::thread([this]() { impl_->run_receiver(); });
        impl_->dqm_thread = std::thread([this]() { impl_->run_dqm_worker(); });
    } catch (...) {
        impl_->stop_requested.store(true);
        impl_->queue_cv.notify_all();
        if (impl_->recv_thread.joinable()) impl_->recv_thread.join();
        if (impl_->dqm_thread.joinable()) impl_->dqm_thread.join();
        if (impl_->http_thread.joinable()) impl_->http_thread.join();
        cleanup_on_start_error();
        throw;
    }
}

void OnlineDqmSession::request_stop() {
    impl_->stop_requested.store(true);
    impl_->queue_cv.notify_all();
}

void OnlineDqmSession::wait_until_idle(std::uint64_t expected_lifetime_messages, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        bool queue_empty = false;
        {
            std::lock_guard<std::mutex> qlk(impl_->queue_mtx);
            queue_empty = impl_->dqm_queue.empty();
        }
        const auto snap = snapshot();
        if ((snap.lifetime_messages >= expected_lifetime_messages || impl_->stream_eos.load()) && queue_empty) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            std::lock_guard<std::mutex> qlk(impl_->queue_mtx);
            if (impl_->dqm_queue.empty() && (!impl_->stream_eos.load() || impl_->worker_finished.load())) return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

void OnlineDqmSession::stop() {
    if (!impl_) return;
    request_stop();
    if (impl_->recv_thread.joinable()) impl_->recv_thread.join();
    if (impl_->dqm_thread.joinable()) impl_->dqm_thread.join();
    if (impl_->http_thread.joinable()) impl_->http_thread.join();
    if (impl_->http_listen_fd >= 0) {
        ::close(impl_->http_listen_fd);
        impl_->http_listen_fd = -1;
    }
    if (impl_->zmq_sock) {
        zmq_close(impl_->zmq_sock);
        impl_->zmq_sock = nullptr;
    }
    if (impl_->zmq_ctx) {
        zmq_ctx_term(impl_->zmq_ctx);
        impl_->zmq_ctx = nullptr;
    }
}

std::string OnlineDqmSession::bound_zmq_endpoint() const {
    return impl_->actual_zmq_ep;
}

std::optional<std::string> OnlineDqmSession::fatal_error() const {
    std::lock_guard<std::mutex> lk(impl_->fatal_mtx);
    return impl_->fatal_err;
}

OnlineMetricsSnapshot OnlineDqmSession::snapshot() const {
    OnlineMetricsSnapshot snap;
    {
        std::lock_guard<std::mutex> mlk(impl_->metrics_mtx);
        snap = impl_->metrics;
    }
    snap.focal_spectrum = evaluate_focal_x_spectrum(snap.focal_x_spectrum);
    return snap;
}

void OnlineDqmSession::reset_display_histograms() {
    std::lock_guard<std::mutex> mlk(impl_->metrics_mtx);
    impl_->reset_display_locked();
}

void OnlineDqmSession::set_auto_reset_on_run_change(bool enabled) {
    std::lock_guard<std::mutex> mlk(impl_->metrics_mtx);
    impl_->metrics.auto_reset_on_run_change = enabled;
}

bool OnlineDqmSession::auto_reset_on_run_change() const {
    std::lock_guard<std::mutex> mlk(impl_->metrics_mtx);
    return impl_->metrics.auto_reset_on_run_change;
}

} // namespace gr
