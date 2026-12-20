#pragma once

#include <TClass.h>
#include <TClonesArray.h>
#include <TEventHeader.h>
#include <TFile.h>
#include <TMWDCHitData.h>
#include <TMWDCTrackingResult.h>
#include <TProcessID.h>
#include <TTimingChargeData.h>
#include <TTree.h>
#include <TTwoSidedPlasticData.h>
#include <TVDCCluster.h>

#include <array>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>

namespace gr::artemis {

using Track = art::TMWDCTrackingResult;
using Hit = art::TMWDCHitData;
using Cluster = art::TVDCCluster;
using Signal = art::TTimingChargeData;
using TwoSided = art::TTwoSidedPlasticData;
using Header = art::TEventHeader;

// Exact 37-branch Artemis TTree order (1 Header + 36 TClonesArray slots).
// Note: Hits are ordered X1, U1, X2, U2 (plane 0,1,2,3), whereas Clusters are
// ordered X1, X2, U1, U2 (plane 0,2,1,3) to match standard Artemis steering.
enum Slot {
    StraightRaw,
    Straight,
    Straight1L,
    Straight1R,
    Straight2L,
    Straight2R,
    Straight3L,
    Straight3R,
    Straight1,
    Straight2,
    Straight3,
    AttenuatedRaw,
    Attenuated,
    Attenuated1L,
    Attenuated1R,
    Attenuated2L,
    Attenuated2R,
    Attenuated3L,
    Attenuated3R,
    Attenuated1,
    Attenuated2,
    Attenuated3,
    VdcRaw,
    Vdc,
    VdcDt,
    HitX1,
    HitU1,
    HitX2,
    HitU2,
    ClustX1,
    ClustX2,
    ClustU1,
    ClustU2,
    Tracks,
    RfRaw,
    Rf,
    Count
};

inline constexpr std::array<int, 4> kHitSlot = {HitX1, HitU1, HitX2, HitU2};
inline constexpr std::array<int, 4> kClusterSlot = {ClustX1, ClustU1, ClustX2, ClustU2};
inline constexpr std::array<int, 6> kStraightSideSlot = {
    Straight1L, Straight1R, Straight2L, Straight2R, Straight3L, Straight3R};
inline constexpr std::array<int, 6> kAttenuatedSideSlot = {
    Attenuated1L, Attenuated1R, Attenuated2L, Attenuated2R, Attenuated3L, Attenuated3R};
inline constexpr std::array<int, 3> kStraightPairSlot = {Straight1, Straight2, Straight3};
inline constexpr std::array<int, 3> kAttenuatedPairSlot = {Attenuated1, Attenuated2, Attenuated3};

inline void require(bool condition, const std::string& msg) {
    if (!condition) throw std::runtime_error(msg);
}

inline constexpr bool needs_clear_c(int i) noexcept {
    switch (i) {
    case StraightRaw:
    case Straight:
    case AttenuatedRaw:
    case Attenuated:
    case VdcRaw:
    case Vdc:
    case VdcDt:
    case RfRaw:
    case Rf:
        return false;
    default:
        return true;
    }
}

inline constexpr int initial_capacity(int i) noexcept {
    if (i == RfRaw || i == Rf) return 1024;
    if (i == VdcRaw || i == Vdc || i == VdcDt) return 256;
    if (i >= HitX1 && i <= HitU2) return 64;
    return 16;
}

inline TClass* element_class(int i) {
    if (i == Tracks) return Track::Class();
    if (i >= HitX1 && i <= HitU2) return Hit::Class();
    if (i >= ClustX1 && i <= ClustU2) return Cluster::Class();
    if ((i >= Straight1 && i <= Straight3) || (i >= Attenuated1 && i <= Attenuated3)) {
        return TwoSided::Class();
    }
    return Signal::Class();
}

struct Profile {
    std::string tree;
    std::string header;
    std::array<std::string, Count> names{};

    bool needs_raw() const noexcept {
        return !names[StraightRaw].empty() || !names[AttenuatedRaw].empty() ||
               !names[VdcRaw].empty() || !names[RfRaw].empty();
    }

    bool needs_two_sided() const noexcept {
        for (int s : kStraightPairSlot) {
            if (!names[s].empty()) return true;
        }
        for (int s : kAttenuatedPairSlot) {
            if (!names[s].empty()) return true;
        }
        return false;
    }

    explicit Profile(const char* path) {
        std::map<std::string, std::string*> fields{
            {"tree", &tree},
            {"header", &header},
            {"tracks", &names[Tracks]},
            {"straight.raw", &names[StraightRaw]},
            {"straight", &names[Straight]},
            {"attenuated.raw", &names[AttenuatedRaw]},
            {"attenuated", &names[Attenuated]},
            {"vdc.raw", &names[VdcRaw]},
            {"vdc", &names[Vdc]},
            {"vdc.dt", &names[VdcDt]},
            {"rf.raw", &names[RfRaw]},
            {"rf", &names[Rf]},
            {"hit.x1", &names[HitX1]},
            {"hit.u1", &names[HitU1]},
            {"hit.x2", &names[HitX2]},
            {"hit.u2", &names[HitU2]},
            {"cluster.x1", &names[ClustX1]},
            {"cluster.u1", &names[ClustU1]},
            {"cluster.x2", &names[ClustX2]},
            {"cluster.u2", &names[ClustU2]},
        };
        for (int j = 0; j < 6; ++j) {
            const std::string suffix = std::to_string(j / 2 + 1) + ((j % 2) ? "R" : "L");
            fields["straight." + suffix] = &names[kStraightSideSlot[static_cast<std::size_t>(j)]];
            fields["attenuated." + suffix] =
                &names[kAttenuatedSideSlot[static_cast<std::size_t>(j)]];
        }
        for (int j = 0; j < 3; ++j) {
            const std::string suffix = std::to_string(j + 1);
            fields["straight." + suffix] = &names[kStraightPairSlot[static_cast<std::size_t>(j)]];
            fields["attenuated." + suffix] =
                &names[kAttenuatedPairSlot[static_cast<std::size_t>(j)]];
        }

        std::ifstream input(path);
        require(input.good(), std::string("cannot open profile: ") + path);
        std::set<std::string> used;
        for (std::string line; std::getline(input, line);) {
            std::istringstream words(line.substr(0, line.find('#')));
            std::string key, value, extra;
            if (!(words >> key)) continue;
            require(fields.count(key) && fields.at(key)->empty() && (words >> value) &&
                        !(words >> extra) &&
                        value.find_first_not_of(
                            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") ==
                            std::string::npos &&
                        (key == "tree" || used.insert(value).second),
                    "invalid or duplicate profile row: " + line);
            *fields.at(key) = value;
        }
        require(input.eof() && !tree.empty() && !names[Tracks].empty(),
                "profile requires 'tree' and 'tracks'");

        // Verify exact Artemis dictionaries (including base classes) for binary compatibility.
        auto check = [](TClass* c, int version, UInt_t checksum) {
            require(c && c->IsLoaded() && c->GetClassVersion() == version &&
                        c->GetCheckSum() == checksum,
                    std::string("unexpected Artemis dictionary: ") + (c ? c->GetName() : "missing"));
        };
        check(Track::Class(), 3, 1332124131u);
        check(art::TTrack::Class(), 1, 2919227059u);
        check(art::TArtemisObject::Class(), 1, 926309889u);
        check(art::TDataObject::Class(), 1, 1248359654u);
        if (!header.empty()) check(Header::Class(), 1, 862158399u);
        check(Hit::Class(), 1, 2049935975u);
        check(Cluster::Class(), 1, 3980846100u);
        check(Signal::Class(), 1, 2338645189u);
        if (needs_two_sided()) check(TwoSided::Class(), 4, 1707619010u);
    }
};

// Addresses passed to ROOT must stay stable for the entire TTree lifetime.
struct Row {
    Header value;
    Header* header = &value;
    std::array<std::unique_ptr<TClonesArray>, Count> storage;
    std::array<TClonesArray*, Count> arrays{};

    explicit Row(const Profile& p) {
        for (int i = 0; i < Count; ++i) {
            if (!p.names[i].empty()) {
                storage[i] = std::make_unique<TClonesArray>(element_class(i), initial_capacity(i));
                arrays[i] = storage[i].get();
            }
        }
    }
    Row(const Row&) = delete;
    Row& operator=(const Row&) = delete;

    void bind(TTree& t, const Profile& p, bool writing) {
        auto connect = [&](const std::string& name, auto** obj) {
            if (writing) {
                require(t.Branch(name.c_str(), obj, 64000, 0) != nullptr, "cannot create " + name);
            } else {
                auto* b = t.GetBranch(name.c_str());
                require(b && std::string(b->GetClassName()) == (*obj)->ClassName() &&
                            t.SetBranchAddress(name.c_str(), obj) == 0,
                        "incompatible branch: " + name);
                b->SetAutoDelete(false);
            }
        };
        if (!writing) t.SetBranchStatus("*", false);
        if (!p.header.empty()) {
            if (!writing) t.SetBranchStatus(p.header.c_str(), true);
            connect(p.header, &header);
        }
        for (int i = 0; i < Count; ++i) {
            if (arrays[i]) {
                if (!writing) t.SetBranchStatus(p.names[i].c_str(), true);
                connect(p.names[i], &arrays[i]);
            }
        }
    }

    template <class T>
    T& append(int slot) {
        auto* a = arrays.at(slot);
        return *static_cast<T*>(a->ConstructedAt(a->GetEntriesFast()));
    }
};

} // namespace gr::artemis
