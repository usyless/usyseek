#include "check.hpp"

#include <usyseek/cli.hpp>

#include <array>

static void test_launcher_cli() {
    using namespace usyseek;
    {
        const auto o = parse_launcher_cli_args({});
        CHECK(!o.show_help && !o.show_version && o.error.empty());
        CHECK(o.action == LauncherCliAction::None);
    }
    for (const std::wstring_view flag : {std::wstring_view{L"-h"}, std::wstring_view{L"--help"}, std::wstring_view{L"/?"}}) {
        const std::array<std::wstring_view, 1> args{flag};
        CHECK(parse_launcher_cli_args(args).show_help);
    }
    {
        const std::array<std::wstring_view, 1> args{L"--version"};
        CHECK(parse_launcher_cli_args(args).show_version);
    }
    {
        const std::array<std::wstring_view, 1> a1{L"--search"};
        CHECK(parse_launcher_cli_args(a1).action == LauncherCliAction::ToggleSearch);
        const std::array<std::wstring_view, 1> a2{L"--index"};
        CHECK(parse_launcher_cli_args(a2).action == LauncherCliAction::StartIndex);
        const std::array<std::wstring_view, 1> a3{L"--stop-index"};
        CHECK(parse_launcher_cli_args(a3).action == LauncherCliAction::StopIndex);
        CHECK(launcher_action_requires_existing_instance(LauncherCliAction::StopIndex));
        const std::array<std::wstring_view, 1> a4{L"--notifications"};
        CHECK(parse_launcher_cli_args(a4).action == LauncherCliAction::OpenNotifications);
        const std::array<std::wstring_view, 1> a5{L"--close-ui"};
        CHECK(parse_launcher_cli_args(a5).action == LauncherCliAction::CloseUi);
        CHECK(launcher_action_requires_existing_instance(LauncherCliAction::CloseUi));
        const std::array<std::wstring_view, 1> a6{L"--quit"};
        CHECK(parse_launcher_cli_args(a6).action == LauncherCliAction::Quit);
        CHECK(launcher_action_requires_existing_instance(LauncherCliAction::Quit));
        CHECK(!launcher_action_requires_existing_instance(LauncherCliAction::StartIndex));
    }
    {
        const std::array<std::wstring_view, 1> a1{L"--settings"};
        const auto o1 = parse_launcher_cli_args(a1);
        CHECK(o1.action == LauncherCliAction::OpenSettings && o1.settings_tab == -1 && o1.error.empty());

        const std::array<std::wstring_view, 2> a2{L"--settings", L"App"};
        const auto o2 = parse_launcher_cli_args(a2);
        CHECK(o2.action == LauncherCliAction::OpenSettings && o2.settings_tab == 1 && o2.error.empty());

        const std::array<std::wstring_view, 2> a3{L"--settings-tab", L"3"};
        const auto o3 = parse_launcher_cli_args(a3);
        CHECK(o3.action == LauncherCliAction::OpenSettings && o3.settings_tab == 3 && o3.error.empty());

        const std::array<std::wstring_view, 1> a4{L"--open-about"};
        const auto o4 = parse_launcher_cli_args(a4);
        CHECK(o4.action == LauncherCliAction::OpenSettings && o4.settings_tab == 3 && o4.error.empty());

        const std::array<std::wstring_view, 2> bad_tab{L"--settings", L"nope"};
        CHECK(!parse_launcher_cli_args(bad_tab).error.empty());
    }
    {
        const std::array<std::wstring_view, 1> bad{L"--wat"};
        CHECK(!parse_launcher_cli_args(bad).error.empty());
    }
    CHECK(format_launcher_cli_help(L"0.5.0").contains(L"--stop-index"));
    CHECK(format_launcher_cli_version(L"0.5.0") == L"usyseek v0.5.0\n");
}

static void test_ui_cli() {
    using namespace usyseek;
    {
        const auto o = parse_ui_cli_args({});
        CHECK(!o.show_help && !o.show_version && o.error.empty());
        CHECK(o.show_pill && !o.show_settings && !o.show_notifications);
    }
    {
        const std::array<std::wstring_view, 4> args{L"--settings", L"about", L"--theme", L"Midnight"};
        const auto o = parse_ui_cli_args(args);
        CHECK(o.error.empty() && o.show_settings && o.settings_tab == 3 && !o.show_pill);
        CHECK(o.theme_arg && *o.theme_arg == L"Midnight");
    }
    {
        const std::array<std::wstring_view, 2> args{L"--test", L"C:\\out"};
        const auto o = parse_ui_cli_args(args);
        CHECK(o.error.empty() && o.test_dir && *o.test_dir == L"C:\\out");
    }
    {
        const std::array<std::wstring_view, 1> args{L"--theme"};
        CHECK(!parse_ui_cli_args(args).error.empty());
    }
    CHECK(format_ui_cli_help(L"0.5.0").contains(L"--theme"));
    CHECK(format_ui_cli_version(L"0.5.0") == L"usyseek-ui v0.5.0\n");
}

static void test_indexer_cli() {
    using namespace usyseek;
    {
        const auto o = parse_indexer_cli_args({});
        CHECK(!o.show_help && !o.show_version && !o.no_everything && !o.export_only && o.error.empty());
    }
    {
        const std::array<std::wstring_view, 2> args{L"--no-everything", L"--export-text"};
        const auto o = parse_indexer_cli_args(args);
        CHECK(o.no_everything && o.export_only && o.error.empty());
    }
    {
        const std::array<std::wstring_view, 1> args{L"-h"};
        CHECK(parse_indexer_cli_args(args).show_help);
    }
    {
        const std::array<std::wstring_view, 1> args{L"--bad"};
        CHECK(!parse_indexer_cli_args(args).error.empty());
    }
    CHECK(format_indexer_cli_help(L"0.5.0").contains(L"--no-everything"));
    CHECK(format_indexer_cli_version(L"0.5.0") == L"usyseek-indexer v0.5.0\n");
}

int main() {
    test_launcher_cli();
    test_ui_cli();
    test_indexer_cli();
    return usyseek::test::failures == 0 ? 0 : 1;
}
