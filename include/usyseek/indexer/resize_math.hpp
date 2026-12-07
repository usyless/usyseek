#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string_view>

namespace usyseek::media {

enum class ResizeMode : uint8_t { Squash, Shortest, Longest, KeepRatio };

[[nodiscard]] inline ResizeMode parse_resize_mode(std::string_view s) noexcept {
    if (s == "shortest") return ResizeMode::Shortest;
    if (s == "longest") return ResizeMode::Longest;
    if (s == "keep_ratio") return ResizeMode::KeepRatio;
    return ResizeMode::Squash;
}

struct TargetSize {
    uint32_t width = 0;
    uint32_t height = 0;

    bool operator==(const TargetSize&) const = default;
};

/// Scales the longest edge to `max_size` keeping aspect ratio, then rounds each side UP to
/// a multiple of `grid_unit` (matching Mistral's `keep_ratio` training transform, where
/// `grid_unit = patch_size * spatial_merge_size = 28`).
[[nodiscard]] inline TargetSize keep_ratio_size(uint32_t src_w, uint32_t src_h, uint32_t max_size, uint32_t grid_unit) noexcept {
    if (src_w == 0 || src_h == 0 || max_size == 0) return {};
    const uint32_t unit = std::max(1u, grid_unit);
    const double scale = static_cast<double>(max_size) / static_cast<double>(std::max(src_w, src_h));
    const auto round_pos = [](double v) noexcept -> uint32_t {
        const long long r = std::llround(v);
        return r > 1 ? static_cast<uint32_t>(r) : 1u;
    };
    const auto align_up = [unit](uint32_t v) noexcept -> uint32_t {
        return (((v - 1u) / unit) + 1u) * unit;
    };
    return {
        .width = align_up(round_pos(static_cast<double>(src_w) * scale)),
        .height = align_up(round_pos(static_cast<double>(src_h) * scale)),
    };
}

} // namespace usyseek::media
