#include "check.hpp"

#include <usyseek/indexer/resize_math.hpp>

using namespace usyseek::media;

int main() {
    CHECK(parse_resize_mode("squash") == ResizeMode::Squash);
    CHECK(parse_resize_mode("shortest") == ResizeMode::Shortest);
    CHECK(parse_resize_mode("longest") == ResizeMode::Longest);
    CHECK(parse_resize_mode("keep_ratio") == ResizeMode::KeepRatio);
    CHECK(parse_resize_mode("unknown") == ResizeMode::Squash);

    // Mistral reference example from image_transforms.py: 200x900 at 672px -> 168x672 (rounds UP to 28)
    CHECK((keep_ratio_size(200, 900, 672, 28) == TargetSize{.width = 168, .height = 672}));
    // 16:9 HD at 448px -> 448x252 (both exact multiples of 28)
    CHECK((keep_ratio_size(1920, 1080, 448, 28) == TargetSize{.width = 448, .height = 252}));
    // Portrait 1080x1920 at 448px -> 252x448
    CHECK((keep_ratio_size(1080, 1920, 448, 28) == TargetSize{.width = 252, .height = 448}));
    // Square 1000x1000 at 448px -> 448x448
    CHECK((keep_ratio_size(1000, 1000, 448, 28) == TargetSize{.width = 448, .height = 448}));
    // Extreme aspect ratio clamps short side to at least 1 grid unit (28)
    CHECK((keep_ratio_size(10000, 40, 448, 28) == TargetSize{.width = 448, .height = 28}));
    // Video size 224px at 16:9 -> 224x140 (round(126)=126 -> ceil28 = 140)
    CHECK((keep_ratio_size(1920, 1080, 224, 28) == TargetSize{.width = 224, .height = 140}));
    // Zero inputs return empty
    CHECK((keep_ratio_size(0, 100, 448, 28) == TargetSize{.width = 0, .height = 0}));
    CHECK((keep_ratio_size(100, 0, 448, 28) == TargetSize{.width = 0, .height = 0}));
    CHECK((keep_ratio_size(100, 100, 0, 28) == TargetSize{.width = 0, .height = 0}));

    return usyseek::test::failures != 0;
}
