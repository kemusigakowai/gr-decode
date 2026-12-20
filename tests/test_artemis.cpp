#include "exporter.hpp"

#include <TBranch.h>
#include <TFile.h>
#include <TTree.h>

#include <array>
#include <cmath>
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

void check(bool cond, const std::string& msg) {
    if (!cond) throw std::runtime_error("test_artemis failed: " + msg);
}

bool near(double a, double b, double eps = 1e-9) {
    return std::isfinite(a) && std::isfinite(b) && std::abs(a - b) <= eps;
}

gr::DetectorCalib make_test_calib() {
    gr::DetectorCalib c{};
    c.pl_ref_left_id = 2;
    c.pl_ref_right_id = 3;
    c.pl_coincidence_ns = 50.0;
    c.vdc_dt_min_ns = -250.0;
    c.vdc_dt_max_ns = 50.0;
    c.rf_enabled = true;
    return c;
}

gr::EventBatch make_synthetic_batch() {
    gr::EventBatch b{};

    auto push_empty_event = [&](std::uint64_t idx, std::uint32_t hbf) {
        b.event_index.push_back(idx);
        b.run.push_back(8027);
        b.hbf_id.push_back(hbf);
        b.has_heartbeat.push_back(1);
        b.has_trigger.push_back(1);
        b.trigger_time_4ns.push_back(100);
        b.trigger_window_flags.push_back(0);
        b.tf_id.push_back(0);
        b.tf_type.push_back(0);
        b.frame_seq.push_back(0);
        b.meta_frame_seq.push_back(0);
        b.trigger_index.push_back(0);
        b.trigger_raw_type.push_back(0);
        b.status_flags.push_back(0);
        b.reference_count.push_back(0);
        b.board_offsets.push_back(b.boards.size());
        b.raw_hit_offsets.push_back(b.raw_hits.size());
        b.signal_offsets.push_back(b.signals.size());
        b.plane_hit_offsets.push_back(b.plane_hits.size());
        b.cluster_offsets.push_back(b.clusters.size());
        b.member_offsets.push_back(b.cluster_members.size());
        b.track_offsets.push_back(b.tracks.size());
    };

    // Event 0: completely empty (0 hits, 0 signals, 0 tracks)
    push_empty_event(0, 1000);

    // Event 1: multi-hit, 2 reference pairs on PS2, attenuated pair on PS1, VDC + RF + track
    b.event_index.push_back(1);
    b.run.push_back(8027);
    b.hbf_id.push_back(1001);
    b.has_heartbeat.push_back(1);
    b.has_trigger.push_back(1);
    b.trigger_time_4ns.push_back(200);
    b.trigger_window_flags.push_back(0);
    b.tf_id.push_back(0);
    b.tf_type.push_back(0);
    b.frame_seq.push_back(1);
    b.meta_frame_seq.push_back(1);
    b.trigger_index.push_back(0);
    b.trigger_raw_type.push_back(0);
    b.status_flags.push_back(0);
    b.reference_count.push_back(2);

    auto add_raw_and_sig = [&](std::uint16_t cat, std::int16_t id,
                               std::uint32_t raw_tdc, std::uint32_t raw_tot,
                               double t_ns, double q_ns) {
        const auto raw_off = static_cast<std::uint32_t>(b.raw_hits.size());
        b.raw_hits.push_back(gr::RawHit{0x2a0, 5, 0, 0x0b, 1, 0, raw_tdc, raw_tot, raw_off});
        b.signals.push_back(gr::CalibratedSignal{cat, id, t_ns, q_ns, raw_off});
    };

    // Straight PS2: 2 left hits x 2 right hits, where (1000,1004) and (1200,1202) match within 50 ns
    // while (1000,1202) and (1200,1004) are > 50 ns apart -> exactly 2 pairs:
    //   pair 1: t=1002, tdiff=-4, q=sqrt(64*100)=80
    //   pair 2: t=1201, tdiff=-2, q=sqrt(25*36)=30
    add_raw_and_sig(gr::signal_cat::kPlasticStraight, 2, 1024000, 65536, 1000.0, 64.0);
    add_raw_and_sig(gr::signal_cat::kPlasticStraight, 3, 1028096, 102400, 1004.0, 100.0);
    add_raw_and_sig(gr::signal_cat::kPlasticStraight, 2, 1228800, 25600, 1200.0, 25.0);
    add_raw_and_sig(gr::signal_cat::kPlasticStraight, 3, 1230848, 36864, 1202.0, 36.0);

    // Attenuated PS1: 1 left x 2 right within 50 ns -> 2 pairs
    add_raw_and_sig(gr::signal_cat::kPlasticAttenuated, 0, 512000, 16384, 500.0, 16.0);
    add_raw_and_sig(gr::signal_cat::kPlasticAttenuated, 1, 522240, 25600, 510.0, 25.0);
    add_raw_and_sig(gr::signal_cat::kPlasticAttenuated, 1, 532480, 36864, 520.0, 36.0);

    // VDC hits:
    //   hit A (id=312, t=900.0): dt vs ref1(1002)=-102 (in (-250,50)), dt vs ref2(1201)=-301 (out)
    //   hit B (id=111, t=1030.0): dt vs ref1(1002)=+28 (in), dt vs ref2(1201)=-171 (in) -> 2 entries!
    //   hit C (id=711, t=1052.0): dt vs ref1(1002)=+50.0 (boundary, strict '<' -> out!),
    //                             dt vs ref2(1201)=-149.0 (in) -> 1 entry!
    add_raw_and_sig(gr::signal_cat::kVdc, 312, 900, 106, 900.0, 106.5);
    add_raw_and_sig(gr::signal_cat::kVdc, 111, 1030, 59, 1030.0, 59.5);
    add_raw_and_sig(gr::signal_cat::kVdc, 711, 1052, 88, 1052.0, 88.5);

    // RF hit
    add_raw_and_sig(gr::signal_cat::kRf, 0, 346534815, 11987, 338412.9, 11.7);

    // One PlaneHit on each plane (0:X1, 1:U1, 2:X2, 3:U2)
    b.plane_hits.push_back(gr::PlaneHit{0, 0, 10, -102.0, 106.5, 4.2, 1002.0, 7, 0});
    b.plane_hits.push_back(gr::PlaneHit{1, 0, 20, -100.0, 60.0, 4.0, 1002.0, 8, 0});
    b.plane_hits.push_back(gr::PlaneHit{2, 0, 30, -98.0, 70.0, 3.8, 1002.0, 9, 0});
    b.plane_hits.push_back(gr::PlaneHit{3, 0, 40, -96.0, 80.0, 3.6, 1002.0, 9, 0});

    // One Cluster on each plane (testing X1/U1/X2/U2 -> kClusterSlot mapping!)
    for (std::uint8_t p = 0; p < 4; ++p) {
        const auto m_off = static_cast<std::uint32_t>(b.cluster_members.size());
        b.cluster_members.push_back(gr::ClusterMember{0, static_cast<std::int16_t>(10 * (p + 1)),
                                                      -100.0, 2.5, p});
        b.clusters.push_back(gr::Cluster{p, 10.0 * (p + 1) + 0.25, -0.5, 1002.0, m_off, m_off + 1});
    }

    // One Track
    gr::Track trk{};
    trk.x_mm = -100.0;
    trk.y_mm = 5.0;
    trk.a_slope = 0.04;
    trk.b_slope = 0.01;
    trk.ssr = 0.25;
    trk.reference_ns = 1002.0;
    trk.track_id = 1;
    b.tracks.push_back(trk);

    b.board_offsets.push_back(b.boards.size());
    b.raw_hit_offsets.push_back(b.raw_hits.size());
    b.signal_offsets.push_back(b.signals.size());
    b.plane_hit_offsets.push_back(b.plane_hits.size());
    b.cluster_offsets.push_back(b.clusters.size());
    b.member_offsets.push_back(b.cluster_members.size());
    b.track_offsets.push_back(b.tracks.size());
    return b;
}

void write_root(const fs::path& out_path,
                const gr::artemis::Profile& profile,
                const gr::EventBatch& batch,
                const gr::DetectorCalib& calib) {
    gr::artemis::Row row(profile);
    gr::artemis::FillScratch scratch;
    TFile file(out_path.c_str(), "RECREATE");
    check(!file.IsZombie(), "cannot create test ROOT file");
    TTree tree(profile.tree.c_str(), "test");
    row.bind(tree, profile, true);
    for (std::size_t ev = 0; ev < batch.num_events(); ++ev) {
        const UInt_t saved_obj_count = TProcessID::GetObjectCount();
        gr::artemis::fill_event(row, scratch, gr::EventView{batch, ev},
                                static_cast<Long64_t>(ev + 1), !profile.header.empty(), 10.0,
                                calib);
        check(tree.Fill() >= 0, "TTree::Fill failed");
        TProcessID::SetObjectCount(saved_obj_count);
    }
    check(tree.Write() > 0, "TTree::Write failed");
    tree.SetDirectory(nullptr);
    file.Close();
}

void test_full_37_branches(const fs::path& repo_dir, const fs::path& tmp_dir) {
    const fs::path prof_path = repo_dir / "examples/e593-full.artprofile";
    const fs::path root_path = tmp_dir / "full37.root";
    const gr::artemis::Profile profile(prof_path.c_str());
    const auto calib = make_test_calib();
    const auto batch = make_synthetic_batch();
    write_root(root_path, profile, batch, calib);

    TFile file(root_path.c_str(), "READ");
    check(!file.IsZombie(), "cannot reopen full37.root");
    auto* tree = file.Get<TTree>("tree");
    check(tree != nullptr, "missing tree");
    check(tree->GetEntries() == 2, "expected 2 entries");

    const std::array<const char*, 37> expected_order = {
        "eventheader",
        "pla_gr_str_raw", "pla_gr_str_cal",
        "pla_gr_str_1l", "pla_gr_str_1r", "pla_gr_str_2l", "pla_gr_str_2r",
        "pla_gr_str_3l", "pla_gr_str_3r",
        "pla_gr_str_1", "pla_gr_str_2", "pla_gr_str_3",
        "pla_gr_att_raw", "pla_gr_att_cal",
        "pla_gr_att_1l", "pla_gr_att_1r", "pla_gr_att_2l", "pla_gr_att_2r",
        "pla_gr_att_3l", "pla_gr_att_3r",
        "pla_gr_att_1", "pla_gr_att_2", "pla_gr_att_3",
        "vdc_gr_raw", "vdc_gr_cal", "vdc_gr_dt",
        "vdc_gr_x1", "vdc_gr_u1", "vdc_gr_x2", "vdc_gr_u2",
        "vdc_gr_clust_x1", "vdc_gr_clust_x2", "vdc_gr_clust_u1", "vdc_gr_clust_u2",
        "vdc_gr", "rf_raw", "rf"
    };
    auto* brs = tree->GetListOfBranches();
    check(brs->GetEntries() == 37, "expected 37 branches");
    for (int i = 0; i < 37; ++i) {
        auto* b = static_cast<TBranch*>(brs->At(i));
        check(std::string(b->GetName()) == expected_order[static_cast<std::size_t>(i)],
              std::string("branch order mismatch at ") + std::to_string(i) + ": got " +
                  b->GetName());
    }

    gr::artemis::Row row(profile);
    row.bind(*tree, profile, false);

    // Event 0: empty
    check(tree->GetEntry(0) > 0, "GetEntry(0) failed");
    check(row.header->GetEventNumber() == 1 && row.header->GetTimestamp() == 1000,
          "ev0 header mismatch");
    for (int i = 0; i < gr::artemis::Count; ++i) {
        check(row.arrays[i]->GetEntriesFast() == 0, "ev0 array should be empty");
    }

    // Event 1: full verification
    check(tree->GetEntry(1) > 0, "GetEntry(1) failed");

    // Task A: *_raw exact raw TDC/TOT
    auto* vdc_raw = row.arrays[gr::artemis::VdcRaw];
    check(vdc_raw->GetEntriesFast() == 3, "vdc_gr_raw count");
    auto* vr0 = dynamic_cast<art::TTimingChargeData*>(vdc_raw->At(0));
    check(vr0 && vr0->GetID() == 312 && near(vr0->GetTiming(), 900.0) &&
              near(vr0->GetCharge(), 106.0) && near(vr0->GetTimestamp(), 0.0),
          "vdc_gr_raw[0] values");

    auto* rf_raw = row.arrays[gr::artemis::RfRaw];
    check(rf_raw->GetEntriesFast() == 1, "rf_raw count");
    auto* rfr0 = dynamic_cast<art::TTimingChargeData*>(rf_raw->At(0));
    check(rfr0 && rfr0->GetID() == 0 && near(rfr0->GetTiming(), 346534815.0) &&
              near(rfr0->GetCharge(), 11987.0),
          "rf_raw[0] values");

    // Task B: vdc_gr_dt multi-reference Cartesian product + strict bounds
    auto* vdc_dt = row.arrays[gr::artemis::VdcDt];
    check(vdc_dt->GetEntriesFast() == 4, "vdc_gr_dt expected 4 entries");
    auto* dt0 = dynamic_cast<art::TTimingChargeData*>(vdc_dt->At(0));
    auto* dt1 = dynamic_cast<art::TTimingChargeData*>(vdc_dt->At(1));
    auto* dt2 = dynamic_cast<art::TTimingChargeData*>(vdc_dt->At(2));
    auto* dt3 = dynamic_cast<art::TTimingChargeData*>(vdc_dt->At(3));
    check(dt0 && dt0->GetID() == 312 && near(dt0->GetTiming(), -102.0) &&
              near(dt0->GetTimestamp(), 1002.0) && near(dt0->GetCharge(), 106.5),
          "vdc_gr_dt[0]");
    check(dt1 && dt1->GetID() == 111 && near(dt1->GetTiming(), 28.0) &&
              near(dt1->GetTimestamp(), 1002.0),
          "vdc_gr_dt[1]");
    check(dt2 && dt2->GetID() == 111 && near(dt2->GetTiming(), -171.0) &&
              near(dt2->GetTimestamp(), 1201.0),
          "vdc_gr_dt[2]");
    check(dt3 && dt3->GetID() == 711 && near(dt3->GetTiming(), -149.0) &&
              near(dt3->GetTimestamp(), 1201.0),
          "vdc_gr_dt[3]");

    // Task C: two-sided plastics + TRef resolution
    auto* ps2 = row.arrays[gr::artemis::Straight2];
    auto* ps2l = row.arrays[gr::artemis::Straight2L];
    auto* ps2r = row.arrays[gr::artemis::Straight2R];
    check(ps2->GetEntriesFast() == 2, "pla_gr_str_2 expected 2 pairs");
    auto* p0 = dynamic_cast<art::TTwoSidedPlasticData*>(ps2->At(0));
    auto* p1 = dynamic_cast<art::TTwoSidedPlasticData*>(ps2->At(1));
    check(p0 && p0->GetID() == 0 && p0->GetHitID() == 1 &&
              near(p0->GetTiming(), 1002.0) && near(p0->GetTDiff(), -4.0) &&
              near(p0->GetCharge(), 80.0) && std::isnan(p0->GetQDiff()) &&
              near(p0->GetTimestamp(), 0.0) &&
              near(p0->GetStoredT1(), 1000.0) && near(p0->GetStoredT2(), 1004.0) &&
              near(p0->GetStoredQ1(), 64.0) && near(p0->GetStoredQ2(), 100.0) &&
              p0->HasValidHit(art::TTwoSidedPlasticData::kT1) &&
              p0->HasValidHit(art::TTwoSidedPlasticData::kQ1) &&
              p0->HasValidHit(art::TTwoSidedPlasticData::kT2) &&
              p0->HasValidHit(art::TTwoSidedPlasticData::kQ2) &&
              p0->GetSide1() == ps2l->At(0) && p0->GetSide2() == ps2r->At(0) &&
              near(p0->GetT1(), 1000.0) && near(p0->GetT2(), 1004.0),
          "pla_gr_str_2[0] full check + TRef");
    check(p1 && p1->GetHitID() == 2 && near(p1->GetTiming(), 1201.0) &&
              near(p1->GetTDiff(), -2.0) && near(p1->GetCharge(), 30.0) &&
              p1->GetSide1() == ps2l->At(1) && p1->GetSide2() == ps2r->At(1),
          "pla_gr_str_2[1] full check + TRef");

    auto* att1 = row.arrays[gr::artemis::Attenuated1];
    check(att1->GetEntriesFast() == 2, "pla_gr_att_1 expected 2 pairs");
    auto* a0 = dynamic_cast<art::TTwoSidedPlasticData*>(att1->At(0));
    auto* a1 = dynamic_cast<art::TTwoSidedPlasticData*>(att1->At(1));
    check(a0 && a0->GetHitID() == 1 && near(a0->GetCharge(), 20.0), "pla_gr_att_1[0]");
    check(a1 && a1->GetHitID() == 2 && near(a1->GetCharge(), 24.0), "pla_gr_att_1[1]");

    // Verify kClusterSlot plane ordering (U1 vs X2 must NOT be swapped!)
    auto* cu1 = dynamic_cast<art::TVDCCluster*>(row.arrays[gr::artemis::ClustU1]->At(0));
    auto* cx2 = dynamic_cast<art::TVDCCluster*>(row.arrays[gr::artemis::ClustX2]->At(0));
    check(cu1 && near(cu1->GetHitPos(), 21.25), "vdc_gr_clust_u1 plane mapping");
    check(cx2 && near(cx2->GetHitPos(), 31.25), "vdc_gr_clust_x2 plane mapping");

    // Verify AuxID on separated side branches
    auto* s2l0 = dynamic_cast<art::TTimingChargeData*>(ps2l->At(0));
    check(s2l0 && s2l0->GetID() == 0 && s2l0->GetAuxID() == 2, "pla_gr_str_2l AuxID");

    // Verify TTree::Draw expressions work cleanly
    tree->ResetBranchAddresses();
    tree->SetBranchStatus("*", true);
    check(tree->Draw("vdc_gr.GetX(400)", "", "goff") == 1, "Draw vdc_gr.GetX(400)");
    check(tree->Draw("vdc_gr_dt.fTiming", "", "goff") == 4, "Draw vdc_gr_dt.fTiming");
    check(tree->Draw("vdc_gr_raw.fTiming", "", "goff") == 3, "Draw vdc_gr_raw.fTiming");
    check(tree->Draw("pla_gr_str_2.fTiming", "", "goff") == 2, "Draw pla_gr_str_2.fTiming");
    check(tree->Draw("rf_raw.fTiming", "", "goff") == 1, "Draw rf_raw.fTiming");
    file.Close();
}

void test_legacy_26_and_partial_profile(const fs::path& repo_dir, const fs::path& tmp_dir) {
    const auto calib = make_test_calib();
    const auto batch = make_synthetic_batch();

    // 1. Existing 26-branch e593.artprofile remains 100% compatible
    {
        const gr::artemis::Profile prof26((repo_dir / "examples/e593.artprofile").c_str());
        const fs::path p26 = tmp_dir / "legacy26.root";
        write_root(p26, prof26, batch, calib);
        TFile f(p26.c_str(), "READ");
        auto* t = f.Get<TTree>("tree");
        check(t && t->GetListOfBranches()->GetEntries() == 26, "legacy 26-branch count");
        f.Close();
    }

    // 2. Partial profile: straight.2 enabled WITHOUT straight.2L / straight.2R (null-safe GetT1!)
    {
        const fs::path partial_prof = tmp_dir / "partial.artprofile";
        {
            std::ofstream os(partial_prof);
            os << "tree tree\ntracks vdc_gr\nstraight.2 pla_gr_str_2\n";
        }
        const gr::artemis::Profile prof(partial_prof.c_str());
        const fs::path out = tmp_dir / "partial.root";
        write_root(out, prof, batch, calib);

        TFile f(out.c_str(), "READ");
        auto* t = f.Get<TTree>("tree");
        check(t && t->GetListOfBranches()->GetEntries() == 2, "partial branch count");
        gr::artemis::Row row(prof);
        row.bind(*t, prof, false);
        check(t->GetEntry(1) > 0, "partial GetEntry(1)");
        auto* p0 = dynamic_cast<art::TTwoSidedPlasticData*>(
            row.arrays[gr::artemis::Straight2]->At(0));
        check(p0 && near(p0->GetTiming(), 1002.0) && near(p0->GetStoredT1(), 1000.0) &&
                  !p0->HasValidHit(art::TTwoSidedPlasticData::kT1) && std::isnan(p0->GetT1()),
              "partial profile null-safe TTwoSidedPlasticData");
        f.Close();
    }
}

} // namespace

int main(int argc, char** argv) try {
    if (argc < 2) {
        std::cerr << "usage: test_artemis <repo_dir>\n";
        return 2;
    }
    const fs::path repo_dir = argv[1];
    const fs::path tmp_dir = fs::temp_directory_path() / "gr_test_artemis";
    fs::remove_all(tmp_dir);
    fs::create_directories(tmp_dir);

    test_full_37_branches(repo_dir, tmp_dir);
    test_legacy_26_and_partial_profile(repo_dir, tmp_dir);

    fs::remove_all(tmp_dir);
    std::cout << "test_artemis: ALL PASSED\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
