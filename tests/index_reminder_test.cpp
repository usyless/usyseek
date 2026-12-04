#include "check.hpp"
#include "usyseek/index_reminder.hpp"

#include <cstdio>

namespace {

void run_index_reminder_tests() {
    using namespace usyseek;

    constexpr int64_t t0 = 1'700'000'000;
    constexpr int64_t day = SECONDS_PER_DAY;

    // 1. Freshness classification (>7d amber/Aging, >30d red/Stale)
    CHECK(classify_index_freshness(0, t0) == IndexFreshness::Unknown);
    CHECK(classify_index_freshness(-1, t0) == IndexFreshness::Unknown);
    CHECK(classify_index_freshness(t0, t0) == IndexFreshness::Fresh);
    CHECK(classify_index_freshness(t0, t0 - 100) == IndexFreshness::Fresh);
    CHECK(classify_index_freshness(t0, t0 + (7 * day)) == IndexFreshness::Fresh);
    CHECK(classify_index_freshness(t0, t0 + (7 * day) + 1) == IndexFreshness::Aging);
    CHECK(classify_index_freshness(t0, t0 + (30 * day)) == IndexFreshness::Aging);
    CHECK(classify_index_freshness(t0, t0 + (30 * day) + 1) == IndexFreshness::Stale);

    // 2. Whole days calculation
    CHECK(days_since_last_index(0, t0) == 0);
    CHECK(days_since_last_index(t0, t0 - 10) == 0);
    CHECK(days_since_last_index(t0, t0 + (8 * day) + 3600) == 8);

    // 3. Stale-index notification scheduling
    // Disabled when N == 0
    CHECK(!should_send_stale_index_notification(t0, t0 + (100 * day), 0, 7, 0, 0));
    // Never fires before first index
    CHECK(!should_send_stale_index_notification(0, t0 + (100 * day), 7, 3, 0, 0));
    // Must be strictly > N days
    CHECK(!should_send_stale_index_notification(t0, t0 + (14 * day), 14, 7, 0, 0));
    CHECK(should_send_stale_index_notification(t0, t0 + (14 * day) + 1, 14, 7, 0, 0));

    // Repeat every M days after first notification
    const int64_t first_notify = t0 + (14 * day) + 10;
    CHECK(!should_send_stale_index_notification(t0, first_notify + (7 * day) - 1, 14, 7, first_notify, t0));
    CHECK(should_send_stale_index_notification(t0, first_notify + (7 * day), 14, 7, first_notify, t0));

    // Repeat == 0 notifies once per stale cycle
    CHECK(!should_send_stale_index_notification(t0, first_notify + (30 * day), 14, 0, first_notify, t0));

    // Re-indexing resets the cycle
    const int64_t t1 = t0 + (20 * day);
    CHECK(!should_send_stale_index_notification(t1, t1 + (10 * day), 14, 0, first_notify, t0));
    CHECK(should_send_stale_index_notification(t1, t1 + (14 * day) + 1, 14, 0, first_notify, t0));
}

} // namespace

int main() {
    try {
        run_index_reminder_tests();
    } catch (...) {
        (void)std::fputs("index_reminder_test: unexpected exception\n", stderr);
        return 1;
    }
    return usyseek::test::failures != 0;
}
