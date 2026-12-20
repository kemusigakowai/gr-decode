#pragma once

#include "calib.hpp"
#include "event.hpp"
#include "event_builder.hpp"
#include "span.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace gr {

enum class ZmqPattern : std::uint8_t {
    PushPull = 0, // Point-to-point pipeline (--pull)
    PubSub = 1,   // Non-intrusive NestDAQ DQM broadcast subscription (default)
};

// Summary and binned Poisson-likelihood Gaussian peak fit of the `focal_x` spectrum.
struct FocalSpectrumSummary {
    std::uint64_t entries{0};
    bool fit_valid{false};
    double peak_x_mm{0.0};
    double sigma_mm{0.0};
    double fwhm_mm{0.0};
    double height_counts_per_bin{0.0};
    double x_min_mm{-600.0};
    double x_max_mm{600.0};
    double zoom_x_min_mm{-30.0};
    double zoom_bin_width_mm{1.0};
    double full_bin_width_mm{10.0};
    std::array<std::int64_t, 61> zoom_bins{};
    std::array<std::int64_t, 120> full_bins_10mm{};
};

FocalSpectrumSummary evaluate_focal_x_spectrum(const FocalSpectrum1D& spectrum,
                                               double half_width_mm = 10.0);

struct OnlineMetricsSnapshot {
    static constexpr std::size_t kXThxNx = 60;
    static constexpr std::size_t kXThxNy = 40;

    // Current run, dispersion scale & auto-reset toggle state
    std::uint64_t current_run{0};
    bool auto_reset_on_run_change{true};
    double kev_per_mm{34.6};

    // Lifetime counters (never reset by UI reset)
    std::uint64_t last_update_unix_ms{0};
    std::uint64_t lifetime_messages{0};
    std::uint64_t lifetime_bytes{0};
    std::uint64_t raw_capture_messages{0};
    std::uint64_t raw_capture_bytes{0};
    std::uint64_t raw_capture_write_errors{0};
    std::uint64_t capture_rotations{0};
    std::uint64_t capture_halted_low_disk{0};
    std::uint64_t free_disk_bytes{0};
    std::uint64_t stream_errors{0};
    std::uint64_t sequence_gaps{0};
    std::uint64_t dqm_dropped_messages{0};
    std::uint64_t reconnect_count{0};
    std::uint64_t lifetime_events{0};
    std::uint64_t lifetime_good_tracks{0};
    bool is_sampled_stream{false};

    // Resettable display counters & histograms
    std::uint64_t display_events{0};
    double event_rate_hz{0.0};
    std::uint64_t display_missing_reference{0};
    std::uint64_t display_unique_reference{0};
    std::uint64_t display_ref_events{0};
    std::uint64_t display_good_tracks{0};
    std::uint64_t display_tracked_reference_events{0};
    double display_track_efficiency{0.0};
    std::array<std::uint64_t, 4> display_plane_hits_ge3{};
    std::array<double, 4> display_plane_efficiency{};
    std::vector<std::string> fem_ids;
    std::vector<std::uint64_t> fem_hit_occupancy;
    double drift_t_min_ns{-250.0};
    double drift_bin_width_ns{15.0};
    std::size_t drift_num_bins{20};
    std::array<std::uint64_t, 20> drift_time_hist_15ns{};
    FocalSpectrum1D focal_x_spectrum{};
    FocalSpectrumSummary focal_spectrum{};
    double xthx_x_min_mm{-600.0};
    double xthx_x_max_mm{600.0};
    double xthx_thx_min_deg{-10.0};
    double xthx_thx_max_deg{10.0};
    std::array<std::uint32_t, kXThxNx * kXThxNy> xthx_heatmap{}; // 60 x 40 thx [deg] vs X [mm]
    std::vector<std::string> capture_segments_written;
    std::vector<std::string> active_warnings;
};

struct OnlineDqmOptions {
    std::string zmq_endpoint{};
    ZmqPattern pattern{ZmqPattern::PubSub};
    bool zmq_bind{false};
    bool is_sampled_stream{false};
    std::filesystem::path raw_capture_output{};
    bool allow_overwrite{false};
    std::uint64_t max_capture_file_bytes{0};
    std::uint64_t min_free_disk_bytes{64ull * 1024ull * 1024ull};
    bool rotate_on_run_change{true};
    bool auto_reset_on_run_change{true};
    bool allow_run_mismatch{true};
    std::size_t max_dqm_queue_messages{256};
    std::uint16_t http_port{0};
    bool enable_http{true};
    const DetectorCalib* calib{nullptr};
    std::optional<PipelineOptions> pipeline_opts{};
    // Optional consumer on the DQM worker, after metrics. Never call ROOT on this thread.
    std::function<void(EventBatch&&)> on_decoded_batch{};
};

class OnlineDqmSession {
public:
    explicit OnlineDqmSession(OnlineDqmOptions opts);
    ~OnlineDqmSession();

    OnlineDqmSession(const OnlineDqmSession&) = delete;
    OnlineDqmSession& operator=(const OnlineDqmSession&) = delete;

    void start();
    void request_stop();
    void wait_until_idle(std::uint64_t expected_lifetime_messages, int timeout_ms = 15000);
    void stop();

    std::string bound_zmq_endpoint() const;
    std::uint16_t bound_http_port() const noexcept { return actual_http_port_.load(); }
    std::optional<std::string> fatal_error() const;

    OnlineMetricsSnapshot snapshot() const;
    void reset_display_histograms();
    void set_auto_reset_on_run_change(bool enabled);
    bool auto_reset_on_run_change() const;

    struct Impl;

private:
    Impl* impl_{nullptr};
    std::atomic<std::uint16_t> actual_http_port_{0};
};

} // namespace gr
