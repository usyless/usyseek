#pragma once

#include <cstdint>

namespace usyseek {

inline constexpr int64_t SECONDS_PER_DAY = 86400;
inline constexpr int64_t INDEX_AGING_DAYS = 7;
inline constexpr int64_t INDEX_STALE_DAYS = 30;
inline constexpr uint32_t DEFAULT_STALE_INDEX_NOTIFY_DAYS = 14;
inline constexpr uint32_t DEFAULT_STALE_INDEX_REPEAT_DAYS = 7;
inline constexpr uint32_t MAX_STALE_INDEX_DAYS = 3650;

enum class IndexFreshness : uint8_t { Unknown, Fresh, Aging, Stale };

/// Classifies how old the last completed index is:
/// - Unknown: never indexed (last_index_unix <= 0)
/// - Fresh:   <= 7 days
/// - Aging:   > 7 days and <= 30 days
/// - Stale:   > 30 days
[[nodiscard]] inline IndexFreshness classify_index_freshness(int64_t last_index_unix, int64_t now_unix) noexcept {
    if (last_index_unix <= 0) return IndexFreshness::Unknown;
    if (now_unix <= last_index_unix) return IndexFreshness::Fresh;
    const int64_t age_s = now_unix - last_index_unix;
    if (age_s > INDEX_STALE_DAYS * SECONDS_PER_DAY) return IndexFreshness::Stale;
    if (age_s > INDEX_AGING_DAYS * SECONDS_PER_DAY) return IndexFreshness::Aging;
    return IndexFreshness::Fresh;
}

/// Whole days elapsed since `last_index_unix` (0 when unknown or in the future).
[[nodiscard]] inline int64_t days_since_last_index(int64_t last_index_unix, int64_t now_unix) noexcept {
    if (last_index_unix <= 0 || now_unix <= last_index_unix) return 0;
    return (now_unix - last_index_unix) / SECONDS_PER_DAY;
}

/// Pure decision logic for firing a stale-index reminder notification:
/// - Disabled when `notify_after_days == 0`.
/// - Never fires before the first index (`last_index_unix <= 0`).
/// - Fires once `(now_unix - last_index_unix) > notify_after_days * 86400`.
/// - After firing for a given `last_index_unix`, repeats every `repeat_every_days` days
///   (or does not repeat if `repeat_every_days == 0`) until `last_index_unix` changes.
[[nodiscard]] inline bool should_send_stale_index_notification(int64_t last_index_unix, int64_t now_unix,
                                                               uint32_t notify_after_days, uint32_t repeat_every_days,
                                                               int64_t last_notify_unix,
                                                               int64_t last_notify_index_unix) noexcept {
    if (notify_after_days == 0) return false;
    if (last_index_unix <= 0 || now_unix <= last_index_unix) return false;
    const int64_t age_s = now_unix - last_index_unix;
    if (age_s <= static_cast<int64_t>(notify_after_days) * SECONDS_PER_DAY) return false;

    if (last_notify_unix <= 0 || last_notify_index_unix != last_index_unix) {
        return true;
    }
    if (repeat_every_days == 0) return false;
    return (now_unix - last_notify_unix) >= static_cast<int64_t>(repeat_every_days) * SECONDS_PER_DAY;
}

} // namespace usyseek
