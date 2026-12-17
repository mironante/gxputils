#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace gxp {
using Bytes = std::span<const std::uint8_t>;
enum class Stage { vertex, fragment };
enum class Category : std::uint8_t { attribute, uniform, sampler, uniform_buffer = 4 };

struct Parameter {
    std::string_view name;
    Category category;
    unsigned type, components, container, semantic, semantic_index;
    std::uint32_t array_size, resource_index;
};

// All views borrow the input. Keep its storage alive and unchanged.
class Program {
public:
    // Empty diagnostic indicates success. Failure clears the previous view.
    std::string_view parse(Bytes input) noexcept;
    Stage stage() const noexcept { return stage_; }
    Bytes bytes() const noexcept { return data_; }
    Bytes primary() const noexcept { return primary_; }
    Bytes secondary() const noexcept { return secondary_; }
    std::size_t parameter_count() const noexcept { return parameters_.size() / 16; }
    std::optional<Parameter> parameter(std::size_t index) const noexcept;

private:
    Stage stage_ = Stage::vertex;
    Bytes data_, primary_, secondary_, parameters_;
};
} // namespace gxp
