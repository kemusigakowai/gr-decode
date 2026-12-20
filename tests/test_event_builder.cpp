#include "gr/event_builder.hpp"
#include "synth_nestdaq.hpp"

#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void check(bool ok, const std::string& msg) {
    if (!ok) throw std::runtime_error("test_event_builder failure: " + msg);
}

void test_meta_slice_window_flags() {
    const auto stream = gr::synth::build_meta_slice_edge_stream(9002);
    gr::EventBuilder eb{};
    gr::EventBatch batch;
    eb.feed_bytes(stream, batch);
    eb.finish(batch);

    check(batch.num_events() == 4, "META/SLICE edge stream emits 4 events");
    check(batch.run[0] == 9002, "run number decoded");
    check(batch.trigger_window_flags[0] == gr::window_flag::kBeforeHbf,
          "trigger 0 at t=20 sets kBeforeHbf");
    check(batch.trigger_window_flags[1] == gr::window_flag::kEarlierBeforeHbf,
          "trigger 1 at t=300 sets kEarlierBeforeHbf");
    check(batch.trigger_window_flags[3] ==
              static_cast<std::uint8_t>(gr::window_flag::kAfterHbf | gr::window_flag::kEarlierBeforeHbf),
          "trigger 3 at t=131000 sets kAfterHbf|kEarlierBeforeHbf");
    check(eb.summary().meta_frames == 1 && eb.summary().slice_frames == 4,
          "meta_frames=1, slice_frames=4");
    check(eb.summary().matched_multi_trigger_slices >= 1,
          "overlapping trigger windows detected");
}

void test_full_wrap_and_fem_status() {
    const auto stream = gr::synth::build_multi_hbf_wrap_full_stream(9001);
    gr::DetectorCalib calib{};
    calib.expected_fems = {
        {0xc0a802a0u, 6u},
        {0xc0a802a9u, 7u},
        {0xc0a802a1u, 6u}, // intentionally absent -> kMissingFem
    };
    calib.fem_channels.assign(calib.expected_fems.size(), {});
    for (std::size_t i = 0; i < calib.expected_fems.size(); ++i) {
        calib.fem_id_to_slot[calib.expected_fems[i].fem_id] = i;
        calib.geo_to_slot[calib.expected_fems[i].fem_id & 0xffffu] = i;
    }
    calib.rebuild_lookup_tables();

    gr::EventBuilderOptions opts{};
    opts.calib = &calib;
    gr::EventBuilder eb(opts);
    gr::EventBatch batch;
    eb.feed_bytes(stream, batch);
    eb.finish(batch);

    check(batch.num_events() == 1, "FULL wrap stream emits 1 triggered event");
    check(batch.has_heartbeat[0] && batch.hbf_id[0] == 0xfffffeu, "HBF wrap preserved");
    check((batch.status_flags[0] & gr::event_status::kMissingFem) != 0,
          "missing FEM flagged in status_flags");
    check(batch.received_fem_mask[0] == 0x3u && batch.expected_fem_mask[0] == 0x7u,
          "FEM masks follow expected hardware slot indices");
    check(batch.raw_hits.size() >= 2, "raw hits decoded across HBF wrap");
}

void test_full_hw_trigger_and_hbf_mode() {
    std::vector<std::uint8_t> stream;
    gr::synth::append_bytes(stream, gr::synth::make_filesnk_v1(9003));
    const std::uint32_t hbfs[3] = {102u, 100u, 101u}; // out of order for hbf_order test
    for (int i = 0; i < 3; ++i) {
        const std::uint32_t tf = static_cast<std::uint32_t>(300 + i);
        const auto [d1, d2] = gr::synth::pack_amaneq_delimiters(hbfs[i], 0);
        std::vector<std::uint64_t> words{
            gr::synth::pack_amaneq_word(0x0b, 6, 7, 500u * 4u, 20),
            gr::synth::pack_amaneq_word(0x0b, 6, 12, 510u * 4u, 25),
            d1, d2};
        std::vector<std::uint8_t> children;
        gr::synth::append_bytes(children, gr::synth::make_stf_v1(tf, 6, 0xc0a802a0u, gr::synth::make_hbf_v1(words)));
        gr::synth::append_bytes(stream, gr::synth::make_timefrm_v1(tf, 1, 0 /* FULL */, children));
    }
    gr::synth::append_bytes(stream, gr::synth::make_filetrl_v1(9003));

    // 1. Hardware trigger mode: fem 0xc0a802a0 channel 7
    {
        gr::EventBuilderOptions opts{};
        opts.full_hw_trigger = gr::FullHardwareTrigger{0xc0a802a0u, 7u};
        opts.hbf_order = true;
        opts.warn_hbf = false;
        gr::EventBuilder eb(opts);
        gr::EventBatch batch;
        eb.feed_bytes(stream, batch);
        eb.finish(batch);
        check(batch.num_events() == 3, "full_hw_trigger emits 3 events");
        check(batch.hbf_id[0] == 100u && batch.hbf_id[1] == 101u && batch.hbf_id[2] == 102u,
              "hbf_order sorted out-of-order HBFs");
        check(batch.trigger_time_4ns[0] == 500u, "trigger_time_4ns derived from hardware trigger hit");
    }

    // 2. Full HBF mode
    {
        gr::EventBuilderOptions opts{};
        opts.full_hbf = true;
        opts.hbf_order = true;
        opts.warn_hbf = false;
        gr::EventBuilder eb(opts);
        gr::EventBatch batch;
        eb.feed_bytes(stream, batch);
        eb.finish(batch);
        check(batch.num_events() == 3, "full_hbf emits 3 HBF events");
        check(batch.hbf_id[0] == 100u && batch.hbf_id[2] == 102u, "full_hbf ordered");
    }
}

void test_hb_delta_24_wrap() {
    check(gr::hb_delta_24(0u, 0xffffffu) == 1, "wrap forward +1");
    check(gr::hb_delta_24(0xffffffu, 0u) == -1, "wrap backward -1");
    check(gr::hb_delta_24(10u, 10u) == 0, "equal HBF delta 0");
}

void test_h5_nested_bad_d2_and_fallback_bucket_separation() {
    // 1. Nested HRTBEAT with 0x1c as 2nd-to-last word and TDC hit 0x0b as last word must throw FormatException.
    {
        const auto [d1, d2_unused] = gr::synth::pack_amaneq_delimiters(42u, 0);
        (void)d2_unused;
        std::vector<std::uint64_t> words{
            gr::synth::pack_amaneq_word(0x0b, 6, 7, 100u * 4u, 20),
            d1,
            gr::synth::pack_amaneq_word(0x0b, 6, 8, 104u * 4u, 20)};
        std::vector<std::uint8_t> children;
        gr::synth::append_bytes(children, gr::synth::make_stf_v1(400u, 6, 0xc0a802a0u, gr::synth::make_hbf_v1(words)));
        std::vector<std::uint8_t> stream;
        gr::synth::append_bytes(stream, gr::synth::make_filesnk_v1(9010));
        gr::synth::append_bytes(stream, gr::synth::make_timefrm_v1(400u, 1, 0 /* FULL */, children));
        gr::synth::append_bytes(stream, gr::synth::make_filetrl_v1(9010));

        gr::EventBuilder eb{};
        gr::EventBatch batch;
        bool caught = false;
        try {
            eb.feed_bytes(stream, batch);
            eb.finish(batch);
        } catch (const gr::FormatException& ex) {
            caught = (ex.diagnostic().code == gr::ErrorCode::InvalidWordTag &&
                      ex.diagnostic().byte_offset > 0);
        }
        check(caught, "H5 nested HRTBEAT with 0x1c + 0x0b throws FormatException(InvalidWordTag)");
    }

    // 2. Delimiter-less fallback bucket (fallback_idx=0) must not merge with real hb_id==0 bucket.
    {
        const auto [d1_zero, d2_zero] = gr::synth::pack_amaneq_delimiters(0u, 0);
        std::vector<std::uint64_t> nodelim_words{
            gr::synth::pack_amaneq_word(0x0b, 6, 1, 200u * 4u, 15)};
        std::vector<std::uint64_t> real_zero_words{
            gr::synth::pack_amaneq_word(0x0b, 6, 2, 210u * 4u, 15),
            d1_zero,
            d2_zero};
        std::vector<std::uint8_t> children;
        gr::synth::append_bytes(children, gr::synth::make_stf_v1(401u, 6, 0xc0a802a0u, gr::synth::make_hbf_v1(nodelim_words)));
        gr::synth::append_bytes(children, gr::synth::make_stf_v1(401u, 6, 0xc0a802a1u, gr::synth::make_hbf_v1(real_zero_words)));
        std::vector<std::uint8_t> stream;
        gr::synth::append_bytes(stream, gr::synth::make_filesnk_v1(9011));
        gr::synth::append_bytes(stream, gr::synth::make_timefrm_v1(401u, 2, 0 /* FULL */, children));
        gr::synth::append_bytes(stream, gr::synth::make_filetrl_v1(9011));

        gr::EventBuilderOptions opts{};
        opts.full_hbf = true;
        opts.hbf_order = false;
        opts.warn_hbf = false;
        gr::EventBuilder eb(opts);
        gr::EventBatch batch;
        eb.feed_bytes(stream, batch);
        eb.finish(batch);

        check(batch.num_events() == 2, "H5 delimiter-less fallback and real hb_id=0 stay separate buckets");
        std::size_t n_has_hb = 0, n_no_hb = 0;
        for (std::size_t i = 0; i < batch.num_events(); ++i) {
            if (batch.has_heartbeat[i]) {
                ++n_has_hb;
                check(batch.hbf_id[i] == 0u, "H5 real bucket retains hb_id == 0");
                check(batch.event_boards(i).size() == 1 && batch.event_boards(i)[0].fem_id == 0xc0a802a1u,
                      "H5 real hb_id=0 bucket contains only delimited board");
            } else {
                ++n_no_hb;
                check(batch.event_boards(i).size() == 1 && batch.event_boards(i)[0].fem_id == 0xc0a802a0u,
                      "H5 delimiter-less bucket contains only non-delimited board");
            }
        }
        check(n_has_hb == 1 && n_no_hb == 1, "H5 exactly one real and one delimiter-less event");
    }
}

} // namespace

int main() {
    test_meta_slice_window_flags();
    test_full_wrap_and_fem_status();
    test_full_hw_trigger_and_hbf_mode();
    test_hb_delta_24_wrap();
    test_h5_nested_bad_d2_and_fallback_bucket_separation();
    std::cout << "test_event_builder OK\n";
    return 0;
}
