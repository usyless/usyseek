#include "check.hpp"

#include <usylibpp/ui/image_orientation.hpp>

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

using usylibpp::ui::apply_exif_orientation_inplace;
using usylibpp::ui::apply_exif_orientation_transpose;
using usylibpp::ui::exif_orientation_swaps_dims;
using usylibpp::ui::exif_oriented_crop_to_source;

template <size_t Bpp>
std::array<uint8_t, Bpp> make_pixel(uint32_t x, uint32_t y) noexcept {
    std::array<uint8_t, Bpp> p{};
    p[0] = static_cast<uint8_t>((x * 7u + 3u) & 0xFFu);
    p[1] = static_cast<uint8_t>((y * 13u + 5u) & 0xFFu);
    p[2] = static_cast<uint8_t>(((x ^ y) * 17u + 11u) & 0xFFu);
    if constexpr (Bpp == 4) {
        p[3] = static_cast<uint8_t>(((x + y) * 5u + 19u) & 0xFFu);
    }
    return p;
}

template <size_t Bpp>
std::vector<uint8_t> make_image(uint32_t w, uint32_t h) {
    std::vector<uint8_t> img(static_cast<size_t>(w) * h * Bpp);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const auto px = make_pixel<Bpp>(x, y);
            std::memcpy(img.data() + ((static_cast<size_t>(y) * w + x) * Bpp), px.data(), Bpp);
        }
    }
    return img;
}

std::pair<uint32_t, uint32_t> expected_dest_coord(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint16_t o) noexcept {
    switch (o) {
        case 2u: return {w - 1u - x, y};
        case 3u: return {w - 1u - x, h - 1u - y};
        case 4u: return {x, h - 1u - y};
        case 5u: return {y, x};
        case 6u: return {h - 1u - y, x};
        case 7u: return {h - 1u - y, w - 1u - x};
        case 8u: return {y, w - 1u - x};
        default: return {x, y};
    }
}

template <size_t Bpp>
void test_all_orientations(uint32_t w, uint32_t h) {
    const auto src = make_image<Bpp>(w, h);
    for (uint16_t o = 1u; o <= 8u; ++o) {
        const bool swapped = exif_orientation_swaps_dims(o);
        const uint32_t ow = swapped ? h : w;
        const uint32_t oh = swapped ? w : h;

        std::vector<uint8_t> out;
        if (swapped) {
            out.resize(static_cast<size_t>(ow) * oh * Bpp);
            apply_exif_orientation_transpose<Bpp>(src.data(), w, h, out.data(), static_cast<size_t>(ow) * Bpp, o);
        } else {
            out = src;
            apply_exif_orientation_inplace<Bpp>(out.data(), w, h, o);
        }

        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                const auto [dx, dy] = expected_dest_coord(x, y, w, h, o);
                const auto want = make_pixel<Bpp>(x, y);
                const uint8_t* got = out.data() + ((static_cast<size_t>(dy) * ow + dx) * Bpp);
                CHECK(std::memcmp(got, want.data(), Bpp) == 0);
            }
        }
    }
}

void test_padded_transpose() {
    constexpr uint32_t w = 41u;
    constexpr uint32_t h = 29u;
    constexpr uint32_t canvas = 64u;
    constexpr uint32_t x0 = (canvas - h) / 2u;
    constexpr uint32_t y0 = (canvas - w) / 2u;
    const auto src = make_image<3>(w, h);
    std::vector<uint8_t> out(static_cast<size_t>(canvas) * canvas * 3u, 0xA5u);
    const size_t stride = static_cast<size_t>(canvas) * 3u;
    apply_exif_orientation_transpose<3>(src.data(), w, h, out.data() + (y0 * stride) + (x0 * 3u), stride, 6u);

    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const auto [dx, dy] = expected_dest_coord(x, y, w, h, 6u);
            const auto want = make_pixel<3>(x, y);
            const uint8_t* got = out.data() + ((y0 + dy) * stride) + ((x0 + dx) * 3u);
            CHECK(std::memcmp(got, want.data(), 3u) == 0);
        }
    }
    // Padding outside the target rect must remain untouched
    CHECK(out[0] == 0xA5u);
    CHECK(out.back() == 0xA5u);
}

void test_crop_equivalence() {
    // Odd non-square source so center-crop rounding differences would show up immediately
    constexpr uint32_t raw_w = 53u;
    constexpr uint32_t raw_h = 39u;
    constexpr uint32_t crop_s = 31u;
    const auto src = make_image<3>(raw_w, raw_h);

    for (uint16_t o = 1u; o <= 8u; ++o) {
        const bool swapped = exif_orientation_swaps_dims(o);
        const uint32_t ow = swapped ? raw_h : raw_w;
        const uint32_t oh = swapped ? raw_w : raw_h;
        const uint32_t ox = (ow - crop_s) / 2u;
        const uint32_t oy = (oh - crop_s) / 2u;

        // Reference: orient full image, then crop [ox, ox + crop_s) x [oy, oy + crop_s)
        std::vector<uint8_t> full;
        if (swapped) {
            full.resize(static_cast<size_t>(ow) * oh * 3u);
            apply_exif_orientation_transpose<3>(src.data(), raw_w, raw_h, full.data(), static_cast<size_t>(ow) * 3u, o);
        } else {
            full = src;
            apply_exif_orientation_inplace<3>(full.data(), raw_w, raw_h, o);
        }
        std::vector<uint8_t> ref(static_cast<size_t>(crop_s) * crop_s * 3u);
        for (uint32_t y = 0; y < crop_s; ++y) {
            std::memcpy(ref.data() + (static_cast<size_t>(y) * crop_s * 3u),
                        full.data() + ((static_cast<size_t>(oy + y) * ow + ox) * 3u),
                        static_cast<size_t>(crop_s) * 3u);
        }

        // Fast path: crop in source coordinates first, then orient only the SxS patch
        const auto sc = exif_oriented_crop_to_source(ow, oh, ox, oy, crop_s, crop_s, o);
        CHECK(sc.w == crop_s && sc.h == crop_s);
        CHECK(sc.x + sc.w <= raw_w && sc.y + sc.h <= raw_h);
        std::vector<uint8_t> patch(static_cast<size_t>(crop_s) * crop_s * 3u);
        for (uint32_t y = 0; y < crop_s; ++y) {
            std::memcpy(patch.data() + (static_cast<size_t>(y) * crop_s * 3u),
                        src.data() + ((static_cast<size_t>(sc.y + y) * raw_w + sc.x) * 3u),
                        static_cast<size_t>(crop_s) * 3u);
        }
        std::vector<uint8_t> fast(static_cast<size_t>(crop_s) * crop_s * 3u);
        if (swapped) {
            apply_exif_orientation_transpose<3>(patch.data(), crop_s, crop_s, fast.data(), static_cast<size_t>(crop_s) * 3u, o);
        } else {
            fast = patch;
            apply_exif_orientation_inplace<3>(fast.data(), crop_s, crop_s, o);
        }
        CHECK(fast == ref);
    }
}

} // namespace

int main() {
    test_all_orientations<4>(71u, 43u);
    test_all_orientations<3>(71u, 43u);
    test_all_orientations<4>(1u, 1u);
    test_padded_transpose();
    test_crop_equivalence();
    return usyseek::test::failures == 0 ? 0 : 1;
}
