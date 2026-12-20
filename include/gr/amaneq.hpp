#pragma once

#include "record_reader.hpp"
#include "span.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>

namespace gr {

enum class AmaneqWordClass : std::uint8_t {
    TdcLeading = 0,
    TdcTrailing = 1,
    HeartbeatDelimiter = 2,
    Throttling = 3,
    Unclassified = 4,
};

struct DecodedAmaneqWord {
    AmaneqWordClass word_class{AmaneqWordClass::Unclassified};
    std::uint8_t tag{0};
    std::uint16_t channel{0};
    std::uint32_t raw_tdc{0};
    bool has_tot{false};
    std::uint32_t raw_tot{0};
    std::uint32_t tdc_4ns{0};
    std::uint32_t heartbeat{0};
    std::uint16_t hb_flags{0};
};

constexpr AmaneqWordClass classify_amaneq_tag(std::uint8_t tag, std::uint16_t fem_type = 5) noexcept {
    if (tag == 0x0b) return AmaneqWordClass::TdcLeading;
    if (tag == 0x1c || tag == 0x1e) return AmaneqWordClass::HeartbeatDelimiter;
    if (fem_type >= 3) {
        if (tag == 0x0d) return AmaneqWordClass::TdcTrailing;
        if (tag == 0x19 || tag == 0x11 || tag == 0x1a || tag == 0x12) return AmaneqWordClass::Throttling;
    }
    return AmaneqWordClass::Unclassified;
}

constexpr bool is_measurement_or_throttle(std::uint8_t tag, std::uint16_t fem_type) noexcept {
    if (tag == 0x0b) return true;
    if (fem_type == 1 || fem_type == 2) return false;
    return tag == 0x0d || tag == 0x19 || tag == 0x11 || tag == 0x1a || tag == 0x12;
}

inline DecodedAmaneqWord unpack_amaneq_word(std::uint64_t word, std::uint16_t fem_type) {
    DecodedAmaneqWord out{};
    out.tag = static_cast<std::uint8_t>((word >> 58) & 0x3fu);
    out.word_class = classify_amaneq_tag(out.tag, fem_type);

    if (out.tag == 0x1c) {
        const bool modern = (fem_type >= 5);
        out.heartbeat = static_cast<std::uint32_t>(modern ? (word & 0xffffffull) : ((word >> 24) & 0xffffull));
        out.hb_flags = static_cast<std::uint16_t>(modern ? ((word >> 40) & 0xffffull) : ((word >> 48) & 0x3ffull));
        return out;
    }
    if (out.tag == 0x1e) {
        return out;
    }

    if (fem_type == 2 || fem_type == 5 || fem_type == 7) {
        out.channel = static_cast<std::uint16_t>((word >> 51) & 0x7full);
        out.raw_tdc = static_cast<std::uint32_t>(word & 0x1fffffffull);
        out.tdc_4ns = out.raw_tdc >> 12;
        if (fem_type != 7) {
            out.has_tot = true;
            out.raw_tot = static_cast<std::uint32_t>((word >> 29) & 0x3fffffull);
        }
    } else if (fem_type == 6) {
        out.channel = static_cast<std::uint16_t>((word >> 50) & 0xffull);
        out.raw_tdc = static_cast<std::uint32_t>((word >> 15) & 0x7ffffull);
        out.tdc_4ns = out.raw_tdc >> 2;
        out.has_tot = true;
        out.raw_tot = static_cast<std::uint32_t>((word >> 34) & 0xffffull);
    } else if (fem_type == 3) {
        out.channel = static_cast<std::uint16_t>((word >> 51) & 0x7full);
        out.raw_tdc = static_cast<std::uint32_t>((word >> 16) & 0x7ffffull);
        out.tdc_4ns = out.raw_tdc >> 2;
        out.has_tot = true;
        out.raw_tot = static_cast<std::uint32_t>((word >> 35) & 0xffffull);
    } else if (fem_type == 1) {
        out.channel = static_cast<std::uint16_t>((word >> 51) & 0x7full);
        out.raw_tdc = static_cast<std::uint32_t>((word >> 24) & 0x7ffffull);
        out.tdc_4ns = out.raw_tdc >> 2;
        out.has_tot = true;
        out.raw_tot = static_cast<std::uint32_t>((word >> 43) & 0xffull);
    } else {
        throw FormatException(ErrorCode::UnsupportedFemType, 0,
                              "unsupported AMANEQ FEM type " + std::to_string(fem_type));
    }
    return out;
}

struct RoleBudget {
    std::uint64_t total_bytes{0};
    std::uint64_t headers{0};
    std::uint64_t trigger_times{0};
    std::uint64_t heartbeat_delimiter{0};
    std::uint64_t tdc_leading{0};
    std::uint64_t tdc_trailing{0};
    std::uint64_t throttling{0};
    std::uint64_t unclassified_words{0};
    std::map<std::string, std::uint64_t> header_bytes_by_kind;
    std::map<std::string, std::uint64_t> record_counts_by_kind;
    std::map<std::uint8_t, std::uint64_t> words_by_tag;

    void add_header(const char* kind_name, std::uint64_t nbytes);
    void add_tag(std::uint8_t tag, std::uint64_t count = 1);
};

struct SourceStats {
    std::uint64_t subframes{0};
    std::uint64_t heartbeats{0};
    std::uint64_t without_tdc{0};
    std::uint64_t without_terminal_delimiter_pair{0};
    std::uint64_t leading{0};
    std::uint64_t trailing{0};
};

struct FrameBudgetReport {
    std::string file{};
    std::uint64_t run{0};
    std::uint64_t bytes{0};
    std::string sha256{};
    RoleBudget all{};
    std::map<std::string, RoleBudget> roles;
    std::map<std::uint16_t, std::uint64_t> timeframe_types;
    std::map<std::string, std::map<std::string, SourceStats>> sources_by_role;

    std::string to_tsv(bool include_header = true) const;
};

FrameBudgetReport inspect_frame_budget(const std::filesystem::path& path);

} // namespace gr
