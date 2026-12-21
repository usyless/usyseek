#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace usyseek {

[[nodiscard]] inline bool cli_ascii_ieq(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        wchar_t ca = a[i];
        wchar_t cb = b[i];
        if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca - L'A' + L'a');
        if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb - L'A' + L'a');
        if (ca != cb) return false;
    }
    return true;
}

[[nodiscard]] inline std::optional<int> parse_settings_tab_arg(std::wstring_view s) noexcept {
    if (s == L"0" || cli_ascii_ieq(s, L"progress") || cli_ascii_ieq(s, L"indexing")) return 0;
    if (s == L"1" || cli_ascii_ieq(s, L"app") || cli_ascii_ieq(s, L"application")) return 1;
    if (s == L"2" || cli_ascii_ieq(s, L"notifications") || cli_ascii_ieq(s, L"notifs")) return 2;
    if (s == L"3" || cli_ascii_ieq(s, L"about")) return 3;
    return std::nullopt;
}

// ---------------------------------------------------------------------------------------------
// usyseek.exe (launcher)
// ---------------------------------------------------------------------------------------------

enum class LauncherCliAction : uint8_t {
    None = 0,
    ToggleSearch,
    OpenSettings,
    OpenNotifications,
    StartIndex,
    StopIndex,
    CloseUi,
    Quit,
};

struct LauncherCliOptions {
    bool show_help = false;
    bool show_version = false;
    LauncherCliAction action = LauncherCliAction::None;
    int settings_tab = -1; // -1 = default/last tab, 0..3 = specific tab
    std::wstring cleanup_update_dir;
    std::wstring error;
};

[[nodiscard]] constexpr bool launcher_action_requires_existing_instance(LauncherCliAction a) noexcept {
    return a == LauncherCliAction::StopIndex || a == LauncherCliAction::CloseUi || a == LauncherCliAction::Quit;
}

[[nodiscard]] inline LauncherCliOptions parse_launcher_cli_args(std::span<const std::wstring_view> args) {
    LauncherCliOptions out;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::wstring_view a = args[i];
        if (a == L"-h" || a == L"--help" || a == L"/?") {
            out.show_help = true;
            return out;
        }
        if (a == L"-v" || a == L"--version") {
            out.show_version = true;
            return out;
        }
        if (a == L"--search" || a == L"--toggle") {
            out.action = LauncherCliAction::ToggleSearch;
        } else if (a == L"--index" || a == L"--start-index") {
            out.action = LauncherCliAction::StartIndex;
        } else if (a == L"--stop-index") {
            out.action = LauncherCliAction::StopIndex;
        } else if (a == L"--notifications") {
            out.action = LauncherCliAction::OpenNotifications;
        } else if (a == L"--open-about") {
            out.action = LauncherCliAction::OpenSettings;
            out.settings_tab = 3;
        } else if (a == L"--settings") {
            out.action = LauncherCliAction::OpenSettings;
            out.settings_tab = -1;
            if (i + 1 < args.size() && !args[i + 1].starts_with(L'-') && args[i + 1] != L"/?") {
                const auto tab = parse_settings_tab_arg(args[i + 1]);
                if (!tab) {
                    out.error = L"Invalid settings tab: ";
                    out.error += args[i + 1];
                    out.error += L" (expected progress, app, notifications, about, or 0-3).";
                    return out;
                }
                out.settings_tab = *tab;
                ++i;
            }
        } else if (a == L"--settings-tab") {
            if (i + 1 >= args.size()) {
                out.error = L"Missing value for --settings-tab (expected progress, app, notifications, about, or 0-3).";
                return out;
            }
            const auto tab = parse_settings_tab_arg(args[++i]);
            if (!tab) {
                out.error = L"Invalid settings tab: ";
                out.error += args[i];
                out.error += L" (expected progress, app, notifications, about, or 0-3).";
                return out;
            }
            out.action = LauncherCliAction::OpenSettings;
            out.settings_tab = *tab;
        } else if (a == L"--close-ui") {
            out.action = LauncherCliAction::CloseUi;
        } else if (a == L"--quit") {
            out.action = LauncherCliAction::Quit;
        } else if (a == L"--cleanup-update") {
            if (i + 1 >= args.size()) {
                out.error = L"Missing directory argument for --cleanup-update.";
                return out;
            }
            out.cleanup_update_dir = std::wstring{args[++i]};
        } else {
            out.error = L"Unknown option: ";
            out.error += a;
            return out;
        }
    }
    return out;
}

[[nodiscard]] inline std::wstring format_launcher_cli_version(std::wstring_view version) {
    std::wstring s;
    s.reserve(16 + version.size());
    s += L"usyseek v";
    s += version;
    s += L'\n';
    return s;
}

[[nodiscard]] inline std::wstring format_launcher_cli_help(std::wstring_view version) {
    std::wstring s;
    s.reserve(1200);
    s += L"usyseek v";
    s += version;
    s += L" — Local semantic image & video search\n\n"
         L"Usage: usyseek [options]\n\n"
         L"Actions:\n"
         L"  --search, --toggle             Show or toggle the search pill\n"
         L"  --settings [tab]               Open Settings (progress, app, notifications, about, or 0-3)\n"
         L"  --settings-tab <tab>           Open Settings directly to the given tab\n"
         L"  --notifications                Open Settings -> Notifications\n"
         L"  --open-about                   Open Settings -> About\n"
         L"  --index, --start-index         Start indexing media files\n"
         L"  --stop-index                   Stop an active indexing run\n"
         L"  --close-ui                     Close the search/settings UI process (keeps tray running)\n"
         L"  --quit                         Quit the running usyseek launcher\n\n"
         L"General:\n"
         L"  -h, --help, /?                 Show this help message and exit\n"
         L"  -v, --version                  Show version information and exit\n\n"
         L"When usyseek is already running, actions are forwarded to the running launcher.\n"
         L"Running usyseek with no arguments starts it in the system tray (or toggles search if already running).\n";
    return s;
}

// ---------------------------------------------------------------------------------------------
// usyseek-ui.exe
// ---------------------------------------------------------------------------------------------

struct UiCliOptions {
    bool show_help = false;
    bool show_version = false;
    bool show_pill = true;
    bool show_settings = false;
    int settings_tab = 0;
    bool show_notifications = false;
    std::optional<std::wstring> theme_arg;
    std::optional<std::wstring> test_dir;
    std::wstring error;
};

[[nodiscard]] inline UiCliOptions parse_ui_cli_args(std::span<const std::wstring_view> args) {
    UiCliOptions out;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::wstring_view a = args[i];
        if (a == L"-h" || a == L"--help" || a == L"/?") {
            out.show_help = true;
            return out;
        }
        if (a == L"-v" || a == L"--version") {
            out.show_version = true;
            return out;
        }
        if (a == L"--settings") {
            out.show_settings = true;
            out.settings_tab = 0;
            out.show_pill = false;
            if (i + 1 < args.size() && !args[i + 1].starts_with(L'-') && args[i + 1] != L"/?") {
                const auto tab = parse_settings_tab_arg(args[i + 1]);
                if (!tab) {
                    out.error = L"Invalid settings tab: ";
                    out.error += args[i + 1];
                    out.error += L" (expected progress, app, notifications, about, or 0-3).";
                    return out;
                }
                out.settings_tab = *tab;
                ++i;
            }
        } else if (a == L"--settings-tab") {
            if (i + 1 >= args.size()) {
                out.error = L"Missing value for --settings-tab (expected progress, app, notifications, about, or 0-3).";
                return out;
            }
            const auto tab = parse_settings_tab_arg(args[++i]);
            if (!tab) {
                out.error = L"Invalid settings tab: ";
                out.error += args[i];
                out.error += L" (expected progress, app, notifications, about, or 0-3).";
                return out;
            }
            out.show_settings = true;
            out.settings_tab = *tab;
            out.show_pill = false;
        } else if (a == L"--notifications") {
            out.show_notifications = true;
            out.show_pill = false;
        } else if (a == L"--show") {
            out.show_pill = true;
        } else if (a == L"--theme") {
            if (i + 1 >= args.size()) {
                out.error = L"Missing theme name for --theme.";
                return out;
            }
            out.theme_arg = std::wstring{args[++i]};
        } else if (a == L"--test") {
            if (i + 1 >= args.size()) {
                out.error = L"Missing output directory for --test.";
                return out;
            }
            out.test_dir = std::wstring{args[++i]};
        } else {
            out.error = L"Unknown option: ";
            out.error += a;
            return out;
        }
    }
    return out;
}

[[nodiscard]] inline std::wstring format_ui_cli_version(std::wstring_view version) {
    std::wstring s;
    s.reserve(20 + version.size());
    s += L"usyseek-ui v";
    s += version;
    s += L'\n';
    return s;
}

[[nodiscard]] inline std::wstring format_ui_cli_help(std::wstring_view version) {
    std::wstring s;
    s.reserve(900);
    s += L"usyseek-ui v";
    s += version;
    s += L" — Search pill and settings UI process\n\n"
         L"Usage: usyseek-ui [options]\n\n"
         L"Options:\n"
         L"  --show                         Show the search pill (default)\n"
         L"  --settings [tab]               Open Settings (progress, app, notifications, about, or 0-3)\n"
         L"  --settings-tab <tab>           Open Settings directly to the given tab\n"
         L"  --notifications                Open Settings -> Notifications\n"
         L"  --theme <name>                 Override the active UI theme\n"
         L"  --test <out-dir>               Run automated UI screenshot capture into <out-dir>\n"
         L"  -h, --help, /?                 Show this help message and exit\n"
         L"  -v, --version                  Show version information and exit\n";
    return s;
}

// ---------------------------------------------------------------------------------------------
// usyseek-indexer.exe
// ---------------------------------------------------------------------------------------------

struct IndexerCliOptions {
    bool show_help = false;
    bool show_version = false;
    bool no_everything = false;
    bool export_only = false;
    std::wstring error;
};

[[nodiscard]] inline IndexerCliOptions parse_indexer_cli_args(std::span<const std::wstring_view> args) {
    IndexerCliOptions out;
    for (const std::wstring_view a : args) {
        if (a == L"-h" || a == L"--help" || a == L"/?") {
            out.show_help = true;
            return out;
        }
        if (a == L"-v" || a == L"--version") {
            out.show_version = true;
            return out;
        }
        if (a == L"--no-everything") {
            out.no_everything = true;
        } else if (a == L"--export-text") {
            out.export_only = true;
        } else {
            out.error = L"Unknown option: ";
            out.error += a;
            return out;
        }
    }
    return out;
}

[[nodiscard]] inline std::wstring format_indexer_cli_version(std::wstring_view version) {
    std::wstring s;
    s.reserve(24 + version.size());
    s += L"usyseek-indexer v";
    s += version;
    s += L'\n';
    return s;
}

[[nodiscard]] inline std::wstring format_indexer_cli_help(std::wstring_view version) {
    std::wstring s;
    s.reserve(700);
    s += L"usyseek-indexer v";
    s += version;
    s += L" — Media scanner and embedding indexer\n\n"
         L"Usage: usyseek-indexer [options]\n\n"
         L"Options:\n"
         L"  --no-everything                Walk included folders directly instead of querying Everything\n"
         L"  --export-text                  Export and optimize the ORT text encoder model and exit\n"
         L"  -h, --help, /?                 Show this help message and exit\n"
         L"  -v, --version                  Show version information and exit\n";
    return s;
}

} // namespace usyseek
