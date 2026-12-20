// Second translation unit verifying header-only <gr/decode.hpp> causes no ODR violations.
#include <gr/decode.hpp>

#include <cstdint>
#include <filesystem>

std::uint64_t count_raw_hits_tu2(const std::filesystem::path& path) {
    std::uint64_t hits = 0;
    gr::for_each_raw_event(
        path,
        [&](const gr::EventBatch& batch, std::size_t slot) {
            hits += batch.event_raw_hits(slot).size();
        },
        {},
        17);
    return hits;
}
