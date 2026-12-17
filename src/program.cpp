#include <gxp/program.hpp>
#include <cstring>

namespace gxp {
namespace {
constexpr std::size_t header_size = 0x9c;

std::uint32_t word(Bytes data, std::size_t offset) {
    return data[offset] | (std::uint32_t(data[offset + 1]) << 8)
        | (std::uint32_t(data[offset + 2]) << 16) | (std::uint32_t(data[offset + 3]) << 24);
}

// Relative offsets are measured from the address of the offset field.
// Check bounds before adding or multiplying on 32-bit targets.
bool section(Bytes data, std::size_t field, std::size_t stride, Bytes& out) {
    const auto count = word(data, field - 4);
    if (!count) return true;
    const auto delta = word(data, field);
    if (delta > data.size() - field) return false;
    const auto start = field + delta;
    if (start < header_size || count > (data.size() - start) / stride) return false;
    out = data.subspan(start, count * stride);
    return true;
}
} // namespace

std::string_view Program::parse(Bytes input) noexcept {
    *this = {};
    if (input.size() < header_size) return "truncated GXP header";
    if (std::memcmp(input.data(), "GXP\0", 4)) return "invalid GXP signature";
    if (input[4] != 1 || input[5] != 5) return "unsupported GXP version (expected 1.5)";
    const auto size = word(input, 8);
    if (size < header_size || size > input.size()) return "invalid declared GXP size";

    Program next;
    next.data_ = input.first(size);
    next.stage_ = (input[0x14] & 1) ? Stage::fragment : Stage::vertex;
    if (!section(next.data_, 0x28, 16, next.parameters_)) return "invalid parameter table";
    if (!section(next.data_, 0x40, 8, next.primary_) || next.primary_.empty())
        return "invalid primary program";
    if (!section(next.data_, 0x48, 8, next.secondary_)) return "invalid secondary program";
    if (!next.secondary_.empty() &&
        0x4cULL + word(input, 0x4c) != 0x48ULL + word(input, 0x48) + next.secondary_.size())
        return "inconsistent secondary program end";
    for (std::size_t i = 0; i < next.parameter_count(); ++i) {
        if (!next.parameter(i)) return "invalid parameter name";
    }
    *this = next;
    return {};
}

std::optional<Parameter> Program::parameter(std::size_t index) const noexcept {
    if (index >= parameter_count()) return std::nullopt;
    const auto row = parameters_.subspan(index * 16, 16);
    const auto offset = static_cast<std::size_t>(row.data() - data_.data());
    const auto delta = word(row, 0);
    if (delta < parameters_.size() - index * 16 || delta >= data_.size() - offset)
        return std::nullopt;
    const auto tail = data_.subspan(offset + delta);
    const auto* name = reinterpret_cast<const char*>(tail.data());
    const auto* end = static_cast<const char*>(std::memchr(name, 0, tail.size()));
    if (!end || end == name) return std::nullopt;
    return Parameter{{name, static_cast<std::size_t>(end - name)}, Category(row[4] & 15),
                     unsigned(row[4]) >> 4, row[5] & 15u, unsigned(row[5]) >> 4,
                     row[6], row[7], word(row, 8), word(row, 12)};
}
} // namespace gxp
