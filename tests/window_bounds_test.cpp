#include "check.hpp"

#include <usyseek/ui/window_bounds.hpp>

#include <array>
#include <print>

using usyseek::ui::GrabbableSpec;
using usyseek::ui::WindowRect;
using usyseek::ui::clamp_rect_to_work_area;
using usyseek::ui::ensure_rect_on_screen;
using usyseek::ui::rect_is_grabbable_in;
using usyseek::ui::scaled_grabbable_spec;

static_assert(clamp_rect_to_work_area({-500, -300, 300, 300}, {0, 0, 1920, 1040}) == WindowRect{0, 0, 800, 600});
static_assert(clamp_rect_to_work_area({2500, 100, 3300, 700}, {0, 0, 1920, 1040}) == WindowRect{1120, 100, 1920, 700});
static_assert(clamp_rect_to_work_area({0, 0, 2500, 1500}, {0, 0, 1920, 1040}) == WindowRect{0, 0, 1920, 1040});

namespace {

void test_clamp_to_work_area() {
    const WindowRect primary{0, 0, 1920, 1040};
    // Completely off-screen left/top -> snapped inside top-left
    CHECK(clamp_rect_to_work_area({-1000, -800, -200, -200}, primary) == (WindowRect{0, 0, 800, 600}));
    // Completely off-screen right/bottom -> snapped inside bottom-right
    CHECK(clamp_rect_to_work_area({3000, 2000, 3800, 2600}, primary) == (WindowRect{1120, 440, 1920, 1040}));
    // Larger than work area -> shrunk to fit
    CHECK(clamp_rect_to_work_area({100, 100, 2500, 1500}, primary) == primary);
    // Negative-origin secondary monitor
    const WindowRect left_mon{-1920, 0, 0, 1040};
    CHECK(clamp_rect_to_work_area({-2500, 200, -1700, 800}, left_mon) == (WindowRect{-1920, 200, -1120, 800}));
}

void test_grabbable_checks() {
    const WindowRect primary{0, 0, 1920, 1040};
    const GrabbableSpec spec{.grab_height = 40, .min_grab_width = 160, .min_grab_height = 24, .require_full_fit = false};

    // Normal on-screen window is grabbable
    CHECK(rect_is_grabbable_in({100, 100, 900, 700}, primary, spec));
    // Overhanging bottom edge is still grabbable because title bar is visible
    CHECK(rect_is_grabbable_in({100, 700, 900, 1300}, primary, spec));
    // Pushed off top edge so title bar is gone -> NOT grabbable
    CHECK(!rect_is_grabbable_in({100, -30, 900, 570}, primary, spec));
    // Pushed behind bottom taskbar so < 24px of title bar is visible -> NOT grabbable
    CHECK(!rect_is_grabbable_in({100, 1025, 900, 1625}, primary, spec));
    // Pushed off left edge leaving only 100px (< 160px) -> NOT grabbable
    CHECK(!rect_is_grabbable_in({-700, 100, 100, 700}, primary, spec));
    // Pushed off left edge leaving 200px (>= 160px) -> grabbable
    CHECK(rect_is_grabbable_in({-600, 100, 200, 700}, primary, spec));
    // Pushed off right edge leaving only 80px (< 160px) -> NOT grabbable
    CHECK(!rect_is_grabbable_in({1840, 100, 2640, 700}, primary, spec));
}

void test_multi_monitor_and_disconnected_monitor() {
    const std::array<WindowRect, 2> dual{
        WindowRect{0, 0, 1920, 1040},
        WindowRect{1920, 0, 3840, 1040},
    };
    const GrabbableSpec spec = scaled_grabbable_spec(96u);

    // Window straddling two monitors is preserved as-is
    const WindowRect straddle{1600, 100, 2400, 700};
    CHECK(ensure_rect_on_screen(straddle, dual, dual[0], spec) == straddle);

    // Window on secondary monitor after secondary monitor is disconnected -> pulled onto primary
    const std::array<WindowRect, 1> single{WindowRect{0, 0, 1920, 1040}};
    const WindowRect on_gone_mon{2200, 120, 3000, 720};
    CHECK(ensure_rect_on_screen(on_gone_mon, single, single[0], spec) == (WindowRect{1120, 120, 1920, 720}));

    // Full-fit mode pulls an overhanging window completely inside work area
    const GrabbableSpec full = scaled_grabbable_spec(96u, 40.0f, 160.0f, 24.0f, true);
    const WindowRect overhang{1500, 700, 2300, 1300};
    CHECK(ensure_rect_on_screen(overhang, single, single[0], full) == (WindowRect{1120, 440, 1920, 1040}));
}

void test_dpi_scaling() {
    const GrabbableSpec s150 = scaled_grabbable_spec(144u, 40.0f, 160.0f, 24.0f, false);
    CHECK(s150.grab_height == 60);
    CHECK(s150.min_grab_width == 240);
    CHECK(s150.min_grab_height == 36);
}

} // namespace

int main() {
    test_clamp_to_work_area();
    test_grabbable_checks();
    test_multi_monitor_and_disconnected_monitor();
    test_dpi_scaling();
    if (usyseek::test::failures > 0) {
        std::println(stderr, "window_bounds_test: {} failure(s)", usyseek::test::failures);
        return 1;
    }
    return 0;
}
