// Feed raw NestDAQ .dat bytes from stdin via gr::EventBuilder::feed_bytes / finish.
// Replace std::cin with your own socket, pipe, or memory buffer source.
#include <gr/decode.hpp>

#include <array>
#include <cstdint>
#include <exception>
#include <iostream>
#include <stdexcept>

int main() try {
    gr::EventBuilder builder;
    gr::EventBatch batch;
    std::uint64_t events = 0;
    std::uint64_t raw_hits = 0;

    auto consume = [&] {
        for (std::size_t i = 0; i < batch.num_events(); ++i) {
            const gr::EventView e{batch, i};
            ++events;
            raw_hits += e.raw_hits().size();
        }
        batch.clear_keep_capacity();
    };

    std::array<std::uint8_t, 65521> buffer{};
    while (std::cin) {
        std::cin.read(reinterpret_cast<char*>(buffer.data()),
                      static_cast<std::streamsize>(buffer.size()));
        const auto n = static_cast<std::size_t>(std::cin.gcount());
        if (n == 0) break;
        builder.feed_bytes({buffer.data(), n}, batch);
        if (batch.num_events() >= 2048) consume();
    }
    if (std::cin.bad() || !std::cin.eof()) {
        throw std::runtime_error("input read failed");
    }

    builder.finish(batch);
    consume();

    std::cout << "events=" << events << " raw_hits=" << raw_hits << '\n';
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
