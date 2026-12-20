#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>

namespace gr {

enum class ErrorCode : std::uint16_t {
    None = 0,
    EmptyInput,
    UnknownMagic,
    ShortHeader,
    InvalidRecordLength,
    TruncatedRecord,
    DataAfterTrailer,
    MissingTrailer,
    DuplicateFileHeader,
    TrailerMismatch,
    ParentIdMismatch,
    SourceCountMismatch,
    DuplicateFem,
    UnsupportedFemType,
    PartialWord,
    FilterCountMismatch,
    InvalidWordTag,
    IoError,
    ConfigError,
};

struct ParseDiagnostic {
    ErrorCode code{ErrorCode::None};
    std::uint64_t byte_offset{0};
    std::string message{};

    bool ok() const noexcept { return code == ErrorCode::None; }
};

class FormatException : public std::runtime_error {
public:
    FormatException(ErrorCode code, std::uint64_t offset, std::string reason)
        : std::runtime_error("byte " + std::to_string(offset) + ": " + reason),
          diag_{code, offset, std::move(reason)} {}

    const ParseDiagnostic& diagnostic() const noexcept { return diag_; }

private:
    ParseDiagnostic diag_;
};

} // namespace gr
