#pragma once

#include "direct_manipulation.hpp"
#include "shared.hpp"
#include "widgets.hpp"
#include "textfield.hpp"
#include "window_bounds.hpp"
#include "window_lifecycle.hpp"
#include "../http.hpp"
#include "../path_rules.hpp"
#include "../storage_info.hpp"
#include "../torch_index.hpp"

#include <shobjidl.h>

#include <algorithm>

namespace usyseek {

struct NugetVersionIndex {
    std::vector<std::string> versions;
};

} // namespace usyseek

namespace usyseek::ui {

class SettingsWindow {
public:
    explicit SettingsWindow(Shared& s) : sh_{s} {}
    SettingsWindow(const SettingsWindow&) = delete;
    SettingsWindow& operator=(const SettingsWindow&) = delete;
    SettingsWindow(SettingsWindow&&) = delete;
    SettingsWindow& operator=(SettingsWindow&&) = delete;
    ~SettingsWindow() {
        stop();
        direct_manip_.shutdown();
        glass_.release();
        target_.release();
        if (hwnd_) DestroyWindow(hwnd_);
    }
    std::function<void(const ThemeEntry*, bool)> open_theme_editor;

    bool create(HINSTANCE inst) {
        inst_ = inst;
        WNDCLASSEXW wc{.cbSize = sizeof(wc)};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = &SettingsWindow::wndproc;
        wc.hInstance = inst;
        wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(101));
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = SETTINGS_CLASS;
        RegisterClassExW(&wc);

        cursor_arrow_ = LoadCursorW(nullptr, IDC_ARROW);
        cursor_hand_ = LoadCursorW(nullptr, IDC_HAND);
        cursor_ibeam_ = LoadCursorW(nullptr, IDC_IBEAM);

        include_filter_field_.placeholder = L"Filter included folders…";
        exclude_filter_field_.placeholder = L"Filter exclusions…";
        exclude_field_.placeholder = L"Pattern or path (e.g. *\\cache or D:\\Temp)";
        model_field_.placeholder = L"PE-Core-L-14-336";
        batch_field_.placeholder = L"Custom";
        stale_notify_field_.placeholder = L"0 = off";
        stale_repeat_field_.placeholder = L"0 = once";
        py_ver_field_.placeholder = L"3.14";
        arch_field_.placeholder = L"gfx1030";
        cuda_field_.placeholder = L"cu126";
        torch_field_.placeholder = L"Optional custom pip args (e.g. --index-url ... torch==2.7.1 torchvision==0.22.1)";
        sync_fields();
        tab_anim_.snap(static_cast<float>(tab_));
        sync_switch_targets(false);
        probe_venv();
        scan_models();
        refresh_db_collections();
        return true;
    }

    [[nodiscard]] HWND hwnd() const noexcept { return hwnd_; }
    [[nodiscard]] bool visible() const noexcept { return hwnd_ != nullptr && IsWindowVisible(hwnd_) != FALSE; }
    WindowTarget& target() noexcept { return target_; }

    void apply_theme() noexcept {
        if (!hwnd_) return;
        if (visible()) apply_window_theme(hwnd_, sh_.theme, false, true);
        target_.set_liquid_glass(glass_active());
        if (!glass_active()) {
            glass_.release();
            sh_.desktop_dupl.reset();
        }
        sync_live_timers();
        full_dirty_ = true;
        invalidate();
    }

    /// Cancels and joins background download/install jobs before tearing down the window.
    void stop() noexcept {
        stop_recording();
        venv_job_.thread = {};
        model_job_.thread = {};
        update_job_.thread = {};
        update_check_thread_ = {};
    }

    void maybe_auto_check_updates() {
        start_update_check(false);
    }

    void show(int tab = -1) {
        const bool was_visible = visible();
        if (!hwnd_ && !ensure_hwnd()) return;
        if (tab >= 0) {
            const int next_tab = std::clamp(tab, 0, 3);
            if (next_tab != tab_) clear_active_field();
            tab_ = next_tab;
            scroll_ = target_scroll_ = 0.0f;
        }
        sync_fields();
        tab_anim_.snap(static_cast<float>(tab_));
        sync_switch_targets(false);
        probe_venv();
        scan_models();
        sh_.poll_indexer(true);
        sh_.reload_notifications();
        sh_.refresh_tags();
        refresh_db_collections();
        last_db_ready_ = sh_.engine.db_ready();
        last_indexer_running_ = sh_.indexer_running;
        sh_.refresh_hotkey_state();
        if (!sh_.test_mode && sh_.on_ui_opened) sh_.on_ui_opened();
        redraw_posted_.store(false, std::memory_order_release);
        full_dirty_ = true;
        pending_dirty_.clear();
        last_tooltip_dirty_.reset();
        apply_window_theme(hwnd_, sh_.theme, false, true);
        if (glass_active()) ensure_window_capture_affinity(hwnd_, true);
        if (!was_visible) {
            ensure_window_on_screen(hwnd_);
            render(false, true);
            ShowWindow(hwnd_, saved_maximized_ ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL);
        } else if (IsIconic(hwnd_)) {
            ShowWindow(hwnd_, SW_RESTORE);
            ensure_window_on_screen(hwnd_);
        } else {
            ensure_window_on_screen(hwnd_);
        }
        SetForegroundWindow(hwnd_);
        SetFocus(hwnd_);
        window_active_ = hwnd_ != nullptr && (GetForegroundWindow() == hwnd_ || GetActiveWindow() == hwnd_);
        sync_caret_timer();
        sync_live_timers();
        if (sh_.visibility_changed) sh_.visibility_changed();
        if (was_visible || saved_maximized_) {
            full_dirty_ = true;
            render();
        }
        ValidateRect(hwnd_, nullptr);
    }

    void hide() {
        if (!hwnd_ || in_modal_ || hiding_) return;
        hiding_ = true;
        const auto reset_hiding = wil::scope_exit([&] { hiding_ = false; });

        stop_recording();
        if (TextField* const tf = std::exchange(active_field_, nullptr)) {
            tf->focused = false;
            tf->caret_on = false;
            sync_caret_timer(false);
            commit_fields();
            if (in_modal_ || !hwnd_) return;
        }

        WINDOWPLACEMENT wp{.length = sizeof(wp)};
        if (GetWindowPlacement(hwnd_, &wp)) {
            saved_placement_ = wp;
            saved_maximized_ = (IsZoomed(hwnd_) != FALSE);
        }

        const HWND h = hwnd_;
        dragging_scroll_ = false;
        dragging_dup_slider_ = false;
        if (std::exchange(in_sizemove_, false) && sh_.on_modal_sizemove) sh_.on_modal_sizemove(false);
        resize_pending_ = false;
        tracking_ = false;
        release_capture_if_owned();
        snap_anims();
        anim_active_ = false;
        raw_hover_id_ = IdNone;
        raw_hover_index_ = 0;
        hover_.set(IdNone, 0, false);
        tooltip_.clear(h, TIMER_TOOLTIP, false);
        pending_dirty_.clear();
        last_tooltip_dirty_.reset();
        full_dirty_ = true;
        window_active_ = false;
        KillTimer(h, TIMER_CARET);
        KillTimer(h, TIMER_POLL);
        KillTimer(h, TIMER_DEVICE);
        set_glass_timer(false);
        atomic_hwnd_.store(nullptr, std::memory_order_release);
        redraw_posted_.store(false, std::memory_order_release);

        // Destroy the HWND so Windows plays its native close animation on every close
        // and its native open animation on every subsequent reopen.
        DestroyWindow(h);
        glass_.release();
        app_icon_.reset();
        target_.release();
        if (sh_.visibility_changed) sh_.visibility_changed();
    }

    void set_tab(int t) noexcept {
        const bool animate = live_visible() && !sh_.test_mode;
        tab_ = t;
        tab_anim_.set(static_cast<float>(t), animate);
        scroll_ = target_scroll_ = 0.0f;
        clear_active_field();
        if (animate) start_anim();
        invalidate();
    }

    void on_display_suspend_changed(bool suspended) {
        if (!hwnd_) return;
        if (suspended) {
            set_glass_timer(false);
            glass_.invalidate_backdrop();
            return;
        }
        if (visible()) {
            sync_live_timers();
            if (sh_.gfx.adapter_stale(hwnd_)) {
                recover();
            } else {
                (void)target_.sync_hdr(true);
                invalidate();
            }
        }
    }

    [[nodiscard]] bool wants_vsync_frame() const noexcept {
        return live_visible() && !sh_.display_suspended && !sh_.test_mode && anim_active_;
    }

    void present_vsync_frame(bool use_vsync) {
        usylibpp::ui::present_vsync_window(
            hwnd_,
            use_vsync,
            [this] noexcept { return wants_vsync_frame(); },
            [this](bool vsync) { return render(false, false, !vsync); });
    }

    void set_modal_sizemove(bool active) noexcept {
        modal_sizemove_ = active;
        sync_glass_timer();
    }

    /// Asks for a repaint; calls made before the next WM_PAINT collapse into one frame, and input is handled first.
    void invalidate() noexcept {
        dirty_ = true;
        full_dirty_ = true;
        if (live_visible()) InvalidateRect(hwnd_, nullptr, FALSE);
    }

    /// Advances pending repaints, animations, and glass backdrop updates when another window's paced drag starves WM_TIMER/WM_PAINT.
    void pump_during_other_drag() {
        if (!live_visible() || in_sizemove_ || rendering_ || sh_.test_mode) return;
        if (glass_active() && !full_dirty_ && !dirty_ && glass_.poll_desktop(sh_.desktop_dupl, sh_.gfx, hwnd_)) {
            full_dirty_ = true;
            dirty_ = true;
        }
        if (dirty_ || anim_active_) {
            render(true);
            if (live_visible() && !anim_active_ && !dirty_) ValidateRect(hwnd_, nullptr);
        }
    }

    bool render(bool from_drag_pump = false, bool allow_hidden = false, bool force_immediate = false) {
        if (!hwnd_ || rendering_ || (!allow_hidden && !live_visible() && !sh_.test_mode)) return false;
        if (!ensure_target()) return false;
        rendering_ = true;
        const auto clear_rendering = wil::scope_exit([&] { rendering_ = false; });
        dirty_ = false;

        const float prev_scroll = scroll_;
        const float prev_tab = tab_anim_.value;
        const float prev_hk = sw_hotkey_.value;
        const float prev_st = sw_startup_.value;
        const float prev_hf = sw_hide_focus_.value;
        const float prev_hw = sw_hw_accel_.value;
        const float prev_au = sw_auto_update_.value;
        if (sh_.test_mode || dragging_scroll_ || std::abs(target_scroll_ - scroll_) >= 0.1f ||
            tab_anim_.active() || sw_hotkey_.active() || sw_startup_.active() || sw_hide_focus_.active() ||
            sw_hw_accel_.active() || sw_auto_update_.active()) {
            full_dirty_ = true;
        }
        if (glass_active() && !full_dirty_ &&
            (!glass_.has_cached_desktop_glass() || glass_.poll_desktop(sh_.desktop_dupl, sh_.gfx, hwnd_))) {
            full_dirty_ = true;
        }

        dirty_dips_scratch_.clear();
        if (!full_dirty_) {
            dirty_dips_scratch_.swap(pending_dirty_);
            if (hover_.in_anim.value != hover_.in_anim.target) queue_hover_dirty(dirty_dips_scratch_, hover_.id, hover_.index, full_dirty_);
            if (hover_.prev_id != IdNone && hover_.out_anim.value != hover_.out_anim.target) {
                queue_hover_dirty(dirty_dips_scratch_, hover_.prev_id, hover_.prev_index, full_dirty_);
            }
        } else {
            pending_dirty_.clear();
        }

        const bool anim = step_anim();
        if (scroll_ != prev_scroll || tab_anim_.value != prev_tab ||
            sw_hotkey_.value != prev_hk || sw_startup_.value != prev_st || sw_hide_focus_.value != prev_hf ||
            sw_hw_accel_.value != prev_hw || sw_auto_update_.value != prev_au) {
            full_dirty_ = true;
        }

        std::optional<D2D1_RECT_F> curr_tip_dirty;
        if (tooltip_visible()) {
            const TooltipLayout tl = measure_tooltip_layout(sh_.fonts, target_.size(), tooltip_.anchor, tooltip_.title, tooltip_.subtitle);
            if (tl.valid) curr_tip_dirty = tl.dirty;
        }
        if (!full_dirty_) {
            if (curr_tip_dirty) dirty_dips_scratch_.push_back(*curr_tip_dirty);
            if (last_tooltip_dirty_ && (!curr_tip_dirty || !rect_equal(*last_tooltip_dirty_, *curr_tip_dirty))) {
                dirty_dips_scratch_.push_back(*last_tooltip_dirty_);
            }
            if (glass_active()) {
                if (curr_tip_dirty) {
                    full_dirty_ = true;
                } else {
                    const float scene_guard_y = tabs_height(target_.size().width) + 32.0f;
                    for (const D2D1_RECT_F& r : dirty_dips_scratch_) {
                        if (r.top < scene_guard_y) {
                            full_dirty_ = true;
                            break;
                        }
                    }
                }
            }
        }

        const bool request_full = std::exchange(full_dirty_, false);
        const bool will_present = request_full || !dirty_dips_scratch_.empty();
        const auto mode = force_immediate ? WindowTarget::PresentMode::Immediate : target_.present_mode_for(in_sizemove_, from_drag_pump);
        bool did_pace = false;
        const bool ok = target_.render_frame(request_full, dirty_dips_scratch_, mode,
                                             [&](std::optional<D2D1_RECT_F> clip, bool full_frame) {
            if (full_frame) {
                hits_.clear();
                Canvas cv{target_, sh_.fonts, hits_, sh_.theme, clip};
                draw(cv);
            } else {
                scratch_hits_.clear();
                Canvas cv{target_, sh_.fonts, scratch_hits_, sh_.theme, clip};
                draw(cv);
            }
        }, &did_pace);
        glass_.end_frame();
        if (!ok) recover();
        last_tooltip_dirty_ = curr_tip_dirty;
        rendering_ = false;
        const bool glass_burst = glass_active() && !modal_sizemove_ && !sh_.display_suspended && !sh_.test_mode && glass_.wants_vsync_burst();
        anim_active_ = live_visible() && (anim || glass_burst);
        if (glass_active()) sync_glass_timer();
        if (did_pace && !from_drag_pump && sh_.on_drag_paced) sh_.on_drag_paced(hwnd_);
        return ok && will_present;
    }

private:
    static constexpr float TABS_H = 52.0f;
    static constexpr float PAD = 24.0f;
    static constexpr float CARD_GAP = 16.0f;
    static constexpr UINT_PTR TIMER_CARET = 1, TIMER_POLL = 3, TIMER_DEVICE = 4, TIMER_TOOLTIP = 5, TIMER_GLASS = 6;

    enum Id : uint8_t {
        IdNone = 0,
        IdTab0,
        IdTab1,
        IdTab2,
        IdTab3,
        IdToggleIndex,
        IdClearDatabase,
        IdRefreshDbs,
        IdUseDbModel,
        IdDeleteDb,
        IdDeleteDbDisabled,
        IdPruneMissingTags,
        IdPruneMissingTagsDisabled,
        IdClearFailed,
        IdClearFailedDisabled,
        IdOpenFailedLog,
        IdFailedRow,
        IdTestNotif,
        IdClearAllNotifs,
        IdDismissNotif,
        IdOpenUpdateAbout,
        IdStartStaleIndex,
        IdScopeAll,
        IdScopeCustom,
        IdAddInclude,
        IdRemoveInclude,
        IdIncludeFilterField,
        IdClearIncludeFilter,
        IdToggleImages,
        IdToggleVideos,
        IdMinKbStep,
        IdStaleNotifyField,
        IdStaleRepeatField,
        IdAddExcludeFolder,
        IdAddExcludePattern,
        IdExcludeField,
        IdExcludeFilterField,
        IdClearExcludeFilter,
        IdRemoveExclude,
        IdLockedExclude,
        // Tab 2
        IdToggleHotkey,
        IdRecordHotkey,
        IdResetHotkey,
        IdToggleStartup,
        IdToggleHideFocus,
        IdToggleHwAccel,
        IdIdleStep,
        IdThumbFit,
        IdThumbDblClick,
        IdPreviewWheelZoom,
        IdDupThresholdSlider,
        IdThemeChip,
        IdThemeChipDisabled,
        IdNewTheme,
        IdDuplicateTheme,
        IdEditTheme,
        IdOpenThemesDir,
        IdReloadThemes,
        IdBrowseModelDir,
        IdModelChip,
        IdUseBuiltinModel,
        IdDownloadBuiltinModel,
        IdDownloadBuiltinDisabled,
        IdRefreshModels,
        IdUseDownloadedModel,
        IdDeleteModel,
        IdDeleteModelDisabled,
        IdModelField,
        IdRepoField,
        IdDownloadModel,
        IdDeviceAuto,
        IdDeviceCpu,
        IdBatchPreset,
        IdBatchField,
        IdResetAutoBatch,
        IdBrowseScript,
        IdClearScript,
        IdBrowseVenv,
        IdBrowseBasePy,
        IdPyVerChip,
        IdPyVerField,
        IdDownloadNugetPy,
        IdBackendChip,
        IdGpuDtypeChip,
        IdArchField,
        IdCudaPreset,
        IdCudaField,
        IdTorchField,
        IdOpenTerminal,
        IdUpdateVenv,
        IdRecreateVenv,
        IdDeleteVenv,
        IdToggleAutoUpdate,
        IdCheckUpdates,
        IdInstallUpdate,
        IdInstallUpdateDisabled,
        IdOpenReleaseUrl,
        IdScrollbar,
    };

    bool refresh_startup_state() noexcept {
        const bool now = is_startup_enabled();
        if (now == startup_enabled_) return false;
        startup_enabled_ = now;
        return true;
    }

    void sync_fields() {
        startup_enabled_ = is_startup_enabled();
        model_field_.set(to_wide(sh_.settings.model_name));
        batch_field_.set(sh_.settings.batch_size > 0 ? to_fixed_wstr(sh_.settings.batch_size).str() : std::wstring{});
        stale_notify_field_.set(to_fixed_wstr(sh_.settings.stale_index_notify_days).str());
        stale_repeat_field_.set(to_fixed_wstr(sh_.settings.stale_index_repeat_days).str());
        py_ver_field_.set(to_wide(sh_.settings.python_version.empty() ? "3.14" : sh_.settings.python_version));
        arch_field_.set(to_wide(sh_.settings.rocm_arch));
        cuda_field_.set(to_wide(sh_.settings.cuda_version));
        torch_field_.set(to_wide(sh_.settings.torch_pip_args));
    }

    struct BuiltinModel {
        std::string_view name;
        std::string_view repo;
        std::wstring_view primary_weights;
        std::wstring_view summary;
    };
    static constexpr std::array<BuiltinModel, 2> BUILTIN_MODELS = {{
        {.name = "PE-Core-L-14-336",
         .repo = "timm/PE-Core-L-14-336",
         .primary_weights = L"open_clip_model.safetensors",
         .summary = L"Perception Encoder (OpenCLIP) · 336 px · English · 8-frame video · timm/PE-Core-L-14-336",},
        {.name = "Mistral-Multimodal-Embed-1B",
         .repo = "mistralai/Mistral-Multimodal-Embed-1B",
         .primary_weights = L"model.safetensors",
         .summary = L"Mistral Dual-Encoder · original aspect ratio (448 px) · multilingual · 16-frame 3D video · mistralai/Mistral-Multimodal-Embed-1B",},
    },};

    [[nodiscard]] static const BuiltinModel* find_builtin_model(std::string_view name) noexcept {
        for (const BuiltinModel& m : BUILTIN_MODELS) {
            if (m.name == name) return &m;
        }
        return nullptr;
    }

    [[nodiscard]] static std::string default_repo_for(std::string_view name) {
        if (const BuiltinModel* m = find_builtin_model(name)) return std::string{m->repo};
        return ulp::str::concat_strings("timm/", name);
    }

    void scan_models() {
        models_.clear();
        const fs::path dir = to_wide(sh_.settings.model_dir);
        std::error_code ec;
        has_shared_tokenizer_ = fs::exists(dir / L"tokenizer.json", ec);
        downloaded_models_ = scan_downloaded_models(dir);
        for (const BuiltinModel& b : BUILTIN_MODELS) {
            models_.emplace_back(b.name);
        }
        for (const auto& m : downloaded_models_) {
            if (m.weights && std::ranges::find(models_, m.name) == models_.end()) {
                models_.push_back(m.name);
            }
        }
        if (std::ranges::find(models_, sh_.settings.model_name) == models_.end()) {
            models_.insert(models_.begin(), sh_.settings.model_name);
        }
        refresh_model_files();
    }

    void refresh_db_collections() {
        const uint64_t seq = ++db_collections_seq_;
        if (!sh_.engine.db_ready()) {
            db_collections_ = scan_edge_collections_on_disk(edge_data_dir());
            return;
        }
        sh_.engine.post([this, seq](Db& db) {
            auto cols = db.list_collections();
            sh_.call([this, seq, cols = std::move(cols)] mutable {
                if (seq != db_collections_seq_) return;
                db_collections_ = cols ? std::move(*cols) : scan_edge_collections_on_disk(edge_data_dir());
                invalidate();
            });
        }, false);
    }

    /// Which files of the selected model are on disk. Returns true when that changed.
    bool refresh_model_files() {
        const fs::path dir = to_wide(sh_.settings.model_dir);
        const std::wstring name = to_wide(sh_.settings.model_name);
        std::error_code ec;
        ModelFiles now;
        const std::wstring weights_file = ulp::str::concat_strings(name, L".safetensors");
        now.weights = fs::exists(dir / weights_file, ec);
        now.weights_bytes = now.weights ? fs::file_size(dir / weights_file, ec) : 0;
        if (ec) now.weights_bytes = 0;
        const bool allow_shared_tok = name != L"Mistral-Multimodal-Embed-1B";
        now.tokenizer = fs::exists(dir / ulp::str::concat_strings(name, L"-tokenizer.json"), ec) ||
                        (allow_shared_tok && fs::exists(dir / L"tokenizer.json", ec));
        now.ort = fs::exists(dir / ulp::str::concat_strings(name, L"-text.ort"), ec);
        now.onnx = fs::exists(dir / ulp::str::concat_strings(name, L"-text.onnx"), ec);
        const bool changed = now != model_files_;
        model_files_ = now;
        return changed;
    }

    bool poll_status() {
        bool changed = sh_.poll_indexer();
        if (sh_.reload_notifications()) changed = true;
        if (refresh_model_files()) {
            scan_models(); // a model was added to or removed from the folder
            changed = true;
        }
        const bool db_ready = sh_.engine.db_ready();
        if (db_ready != last_db_ready_ || sh_.indexer_running != last_indexer_running_) {
            last_db_ready_ = db_ready;
            last_indexer_running_ = sh_.indexer_running;
            refresh_db_collections();
            changed = true;
        }
        return changed;
    }

    void probe_venv() {
        const fs::path vdir = to_wide(sh_.settings.venv_dir);
        venv_ = read_venv(vdir);
        venv_pkgs_.clear();
        if (!venv_.exists) return;
        std::error_code ec;
        const fs::path sp = venv_.site_packages.empty() ? (vdir / L"Lib" / L"site-packages") : fs::path{venv_.site_packages};
        if (!fs::exists(sp, ec)) return;
        std::vector<std::wstring> found;
        for (const auto& e : fs::directory_iterator(sp, ec)) {
            if (!e.is_directory(ec)) continue;
            const std::wstring name = e.path().filename().wstring();
            if (!name.ends_with(L".dist-info")) continue;
            const std::wstring stem = name.substr(0, name.size() - 10);
            for (const std::wstring_view want : {L"torch-", L"open_clip_torch-", L"timm-", L"safetensors-", L"onnxruntime-"}) {
                if (_wcsnicmp(stem.c_str(), want.data(), want.size()) == 0) {
                    std::wstring label = stem;
                    std::ranges::replace(label, L'_', L'-');
                    found.push_back(std::move(label));
                }
            }
        }
        std::ranges::sort(found);
        for (size_t i = 0; i < found.size(); ++i) {
            if (i) venv_pkgs_ += L", ";
            venv_pkgs_ += found[i];
        }
    }

    // ------------------------------------------------------------------------------------------
    // Device handling
    // ------------------------------------------------------------------------------------------

    bool ensure_target() {
        if (target_.ready()) return true;
        if ((!sh_.gfx.ready() || sh_.gfx.device_lost()) && !sh_.gfx.recover(hwnd_)) {
            SetTimer(hwnd_, TIMER_DEVICE, 250, nullptr);
            return false;
        }
        if (!target_.rebuild()) {
            SetTimer(hwnd_, TIMER_DEVICE, 250, nullptr);
            return false;
        }
        KillTimer(hwnd_, TIMER_DEVICE);
        return true;
    }

    void recover() {
        glass_.release();
        sh_.desktop_dupl.reset();
        target_.release();
        sh_.gfx.recover(hwnd_);
        sh_.thumbs.reset_gpu();
        full_dirty_ = true;
        pending_dirty_.clear();
        last_tooltip_dirty_.reset();
        SetTimer(hwnd_, TIMER_DEVICE, 100, nullptr);
    }

    // ------------------------------------------------------------------------------------------
    // Drawing primitives
    // ------------------------------------------------------------------------------------------

    [[nodiscard]] float hover_alpha(int id, int idx = 0) const noexcept {
        return hover_.alpha(id, idx);
    }

    void draw_button(Canvas& cv, D2D1_RECT_F r, wchar_t icon_g, std::wstring_view label, int id, int idx = 0,
                     int style = 0 /* 0=secondary, 1=primary, 2=danger, 3=ghost */) {
        ui::draw_button(cv, target_, sh_.gfx, glass_, hover_alpha(id, idx), r, icon_g, label, id, idx, style);
    }

    static void draw_disabled_button(Canvas& cv, D2D1_RECT_F r, wchar_t icon_g, std::wstring_view label, int id, int idx = 0) {
        ui::draw_disabled_button(cv, r, icon_g, label, id, idx);
    }

    void draw_switch(Canvas& cv, float right_x, float cy, bool on, int id, int idx = 0) {
        ui::draw_switch(cv, target_, sh_.gfx, glass_, hover_alpha(id, idx), switch_anim_value(id, on), right_x, cy, id, idx);
    }

    static float error_row_height(Canvas& cv, std::wstring_view message, float row_w) {
        return text_height(cv, message, Font::Caption, row_w - 22.0f, 20.0f);
    }

    static void draw_error_row(Canvas& cv, std::wstring_view message, float x, float y, float row_w, float h) {
        cv.icon(glyph::warning, rect(x, y, 18.0f, 20.0f), cv.theme().error, Font::IconSmall);
        cv.text_wrap(message, rect(x + 22.0f, y, row_w - 22.0f, h), Font::Caption, cv.theme().error);
    }

    static float radio_height(Canvas& cv, float w, std::wstring_view title, std::wstring_view desc) {
        return 8.0f + text_height(cv, title, Font::BodySemi, w - 54.0f, 20.0f) + text_height(cv, desc, Font::Caption, w - 54.0f, 18.0f) + 10.0f;
    }

    void draw_radio(Canvas& cv, D2D1_RECT_F r, bool on, std::wstring_view title, std::wstring_view desc, int id) {
        const float ha = hover_alpha(id);
        const float rad = std::min(height(r) * 0.5f, offset_radius(cv.theme().button_radius, 2.0f));
        if (is_liquid_glass(cv.theme())) {
            const bool dark = cv.theme().dark_mode;
            const D2D1_COLOR_F bg = on
                ? with_alpha(cv.theme().primary, dark ? 0.24f : 0.20f)
                : with_alpha(lerp_color(cv.theme().surface_low, cv.theme().surface_high, ha),
                             dark ? lerp(0.24f, 0.36f, ha) : lerp(0.36f, 0.50f, ha));
            const D2D1_COLOR_F bd = on
                ? cv.theme().primary
                : with_alpha(hex(0xffffff), dark ? lerp(0.16f, 0.30f, ha) : lerp(0.50f, 0.78f, ha));
            const GlassStyle gs = make_control_glass_style(cv.theme(), rad, bg, 1.0f, 0.0f, 10.0f, lerp(1.05f, 1.09f, ha));
            if (!glass_.draw_cached_glass(cv, target_, sh_.gfx, r, gs)) {
                draw_glass_box(cv, r, rad, bg, bd, on ? 1.5f : 1.0f);
            } else {
                cv.stroke_round(r, rad, with_alpha(hex(0x000000), dark ? 0.24f : 0.08f), 1.0f);
                if (on) cv.stroke_round(r, rad, cv.theme().primary, 1.5f);
            }
        } else {
            cv.fill_round(r, rad, on ? with_alpha(cv.theme().primary_container, 0.32f) : lerp_color(cv.theme().surface_low, cv.theme().surface_high, ha));
            cv.stroke_round(r, rad, on ? cv.theme().primary : cv.theme().outline_variant, on ? 1.5f : 1.0f);
        }
        const D2D1_POINT_2F c{.x = r.left + 22.0f, .y = (r.top + r.bottom) * 0.5f};
        cv.stroke_circle(c, 8.0f, on ? cv.theme().primary : cv.theme().outline, 1.8f);
        if (on) cv.fill_circle(c, 4.5f, cv.theme().primary);
        const float title_h = text_height(cv, title, Font::BodySemi, width(r) - 54.0f, 20.0f);
        const float desc_h = text_height(cv, desc, Font::Caption, width(r) - 54.0f, 18.0f);
        cv.text_wrap(title, rect(r.left + 42.0f, r.top + 8.0f, width(r) - 54.0f, title_h), Font::BodySemi, cv.theme().on_surface);
        cv.text_wrap(desc, rect(r.left + 42.0f, r.top + 8.0f + title_h, width(r) - 54.0f, desc_h), Font::Caption, cv.theme().on_surface_variant);
        cv.hit(r, id);
    }

    void draw_theme_chip(Canvas& cv, D2D1_RECT_F r, const ThemeEntry& te, bool selected, int idx, bool disabled = false) {
        const float ha = disabled ? 0.0f : hover_alpha(IdThemeChip, idx);
        const D2D1_COLOR_F fg = disabled
            ? with_alpha(cv.theme().on_surface_variant, 0.50f)
            : (selected ? cv.theme().on_primary_container : cv.theme().on_surface);
        const float rad = std::min(cv.theme().button_radius, height(r) * 0.5f);
        if (is_liquid_glass(cv.theme()) && !disabled) {
            const bool dark = cv.theme().dark_mode;
            const D2D1_COLOR_F bg = selected
                ? with_alpha(cv.theme().primary, dark ? lerp(0.26f, 0.38f, ha) : lerp(0.22f, 0.32f, ha))
                : with_alpha(cv.theme().surface_high, dark ? lerp(0.26f, 0.42f, ha) : lerp(0.40f, 0.58f, ha));
            const D2D1_COLOR_F bd = selected
                ? cv.theme().primary
                : with_alpha(hex(0xffffff), dark ? lerp(0.18f, 0.34f, ha) : lerp(0.54f, 0.80f, ha));
            const GlassStyle gs = make_control_glass_style(cv.theme(), rad, bg, 1.0f, 0.0f, 9.0f, lerp(1.06f, 1.11f, ha));
            if (!glass_.draw_cached_glass(cv, target_, sh_.gfx, r, gs)) {
                draw_glass_box(cv, r, rad, bg, bd, selected ? 1.5f : 1.0f);
            } else {
                cv.stroke_round(r, rad, with_alpha(hex(0x000000), dark ? 0.26f : 0.09f), 1.0f);
                if (selected) cv.stroke_round(r, rad, cv.theme().primary, 1.5f);
            }
        } else {
            const D2D1_COLOR_F bg = disabled
                ? with_alpha(cv.theme().surface_high, 0.45f)
                : (selected
                       ? lerp_color(with_alpha(cv.theme().primary_container, 0.55f), with_alpha(cv.theme().primary_container, 0.78f), ha)
                       : lerp_color(cv.theme().surface_high, cv.theme().surface_highest, ha));
            const D2D1_COLOR_F border = disabled
                ? with_alpha(cv.theme().outline_variant, 0.45f)
                : (selected ? cv.theme().primary : cv.theme().outline_variant);
            cv.fill_round(r, rad, bg);
            cv.stroke_round(r, rad, border, selected ? 1.5f : 1.0f);
        }
        const D2D1_POINT_2F dot{.x = r.left + 15.0f, .y = (r.top + r.bottom) * 0.5f};
        cv.fill_circle(dot, 5.0f, disabled ? with_alpha(te.swatch, 0.45f) : te.swatch);
        cv.stroke_circle(dot, 5.0f, with_alpha(cv.theme().on_surface, disabled ? 0.14f : 0.25f), 1.0f);
        cv.text(te.name_w, rect(r.left + 26.0f, r.top, width(r) - 34.0f, height(r)), Font::SmallSemi, fg);
        cv.hit(r, disabled ? IdThemeChipDisabled : IdThemeChip, idx);
    }

    static float card_begin(Canvas& cv, float x, float y, float w, float h) {
        return ui::card_begin(cv, x, y, w, h, CARD_GAP);
    }

    // ------------------------------------------------------------------------------------------
    // Main draw
    // ------------------------------------------------------------------------------------------

    struct TabDef {
        wchar_t g;
        const wchar_t* label;
        int id;
    };

    static constexpr std::array<TabDef, 4> tab_defs() noexcept {
        return {{
            {.g = glyph::clock, .label = L"Embeddings & Progress", .id = IdTab0},
            {.g = glyph::settings, .label = L"Application & Venv Settings", .id = IdTab1},
            {.g = glyph::warning, .label = L"Notifications", .id = IdTab2},
            {.g = glyph::info, .label = L"About", .id = IdTab3},
        },};
    }

    FixedWString<64> tab_label(int i) const noexcept {
        constexpr auto tabs = tab_defs();
        FixedWString<64> s{tabs[static_cast<size_t>(i)].label};
        if (i == 2 && !sh_.notifications.empty()) {
            s.append(L" (");
            s.append(format_count(sh_.notifications.size()));
            s.push_back(L')');
        }
        return s;
    }

    struct TabLayout {
        std::array<FlowPlacement, 4> placements{};
        float height = 0.0f;
    };

    TabLayout tab_layout(float total_w) const {
        std::array<FlowItem, 4> items; // NOLINT(cppcoreguidelines-pro-type-member-init)
        for (size_t i = 0; i < items.size(); ++i) {
            items[i] = {.width = sh_.fonts.measure(tab_label(static_cast<int>(i)), Font::BodySemi) + 46.0f, .height = TABS_H - 16.0f, .grow = false};
        }
        TabLayout out;
        out.height = flow_layout_into(items, 8.0f, 8.0f, total_w - (PAD * 2.0f), out.placements);
        return out;
    }

    [[nodiscard]] float tabs_height(float total_w) const {
        return tab_layout(total_w).height + 16.0f;
    }

    [[nodiscard]] bool glass_active() const noexcept { return sh_.theme.is_liquid_glass; }

    [[nodiscard]] bool tooltip_visible() const noexcept {
        return tooltip_.alpha.value > 0.008f && (!tooltip_.title.empty() || !tooltip_.subtitle.empty());
    }

    void draw(Canvas& cv) {
        const D2D1_SIZE_F sz = target_.size();
        const bool glass = glass_active();
        const TabLayout tlayout = tab_layout(sz.width);
        const float strip_h = tlayout.height + 16.0f;
        const bool need_scene = glass && (!cv.dirty_clip() || cv.dirty_clip()->top < strip_h + 24.0f || tooltip_visible());
        const bool has_scene = need_scene && glass_.begin_scene(cv, target_);
        if (glass) {
            if (!glass_.draw_desktop_glass(sh_.desktop_dupl, cv, target_, sh_.gfx, hwnd_, D2D1::RectF(0.0f, 0.0f, sz.width, sz.height),
                                           make_desktop_glass_style(cv.theme(), 0.0f, true, cv.theme().settings_bg_alpha))) {
                cv.fill(D2D1::RectF(0, 0, sz.width, sz.height), with_alpha(cv.theme().bg, cv.theme().settings_bg_alpha));
            }
        } else {
            cv.fill(D2D1::RectF(0, 0, sz.width, sz.height), with_alpha(cv.theme().bg, cv.theme().settings_bg_alpha));
        }

        if (!glass) draw_tabs(cv, sz, strip_h, tlayout);

        const D2D1_RECT_F view = D2D1::RectF(0, strip_h + 1.0f, sz.width, sz.height);
        view_rect_ = view;
        cv.push_clip(view);

        const float cw = std::min(860.0f, sz.width - (PAD * 2.0f));
        const float cx = std::round((sz.width - cw) * 0.5f);
        float y = view.top + PAD - scroll_;

        if (tab_ == 0) {
            y = draw_tab_progress(cv, cx, y, cw);
        } else if (tab_ == 1) {
            y = draw_tab_settings(cv, cx, y, cw);
        } else if (tab_ == 2) {
            y = draw_tab_notifications(cv, cx, y, cw);
        } else {
            y = draw_tab_about(cv, cx, y, cw);
        }

        content_h_ = (y + scroll_ - view.top) + PAD;
        cv.pop_clip();

        const float ms = max_scroll();
        if (scroll_ > ms) {
            scroll_ = ms;
            target_scroll_ = std::min(target_scroll_, ms);
            invalidate();
        }
        if (ms > 0.0f) {
            const float track_h = height(view) - 8.0f;
            const float thumb_h = std::max(28.0f, track_h * height(view) / content_h_);
            const float ty = view.top + 4.0f + ((track_h - thumb_h) * (scroll_ / ms));
            const float ha = dragging_scroll_ ? 1.0f : hover_alpha(IdScrollbar);
            const D2D1_RECT_F tr = D2D1::RectF(view.right - lerp(7.0f, 9.0f, ha), ty, view.right - 3.0f, ty + thumb_h);
            cv.fill_round(tr, 3.0f, with_alpha(cv.theme().on_surface_variant, lerp(0.28f, 0.55f, ha)));
            cv.hit(D2D1::RectF(view.right - 12.0f, view.top, view.right, view.bottom), IdScrollbar);
            scroll_thumb_ = tr;
        }

        if (has_scene) glass_.end_scene(target_);
        if (need_scene) {
            const D2D1_RECT_F strip_r = D2D1::RectF(0.0f, 0.0f, sz.width, strip_h);
            if (!has_scene || !glass_.draw_scene_glass(cv, target_, sh_.gfx, strip_r, make_overlay_glass_style(cv.theme(), 0.0f, 1.8f))) {
                cv.fill(strip_r, with_alpha(cv.theme().surface_high, cv.theme().dark_mode ? 0.56f : 0.72f));
            }
            draw_tabs(cv, sz, strip_h, tlayout);
        }
        draw_tooltip(cv, glass_, target_, sh_.gfx, sz, tooltip_.anchor, tooltip_.title, tooltip_.subtitle, tooltip_.alpha.value);
    }

    [[nodiscard]] const wchar_t* tooltip_text(int id) const noexcept {
        switch (id) {
            case IdRemoveInclude: return L"Remove folder";
            case IdRemoveExclude: return L"Remove exclusion";
            case IdLockedExclude: return L"System exclusion (cannot be removed)";
            case IdClearFailed: return L"Clear failed list and retry indexing";
            case IdClearFailedDisabled: return L"Stop indexing before retrying failed files";
            case IdDeleteDbDisabled: return L"Stop indexing before deleting a database";
            case IdPruneMissingTagsDisabled: return prune_checking_ ? L"Checking files on disk…" : L"Stop indexing before pruning tags";
            case IdDeleteModelDisabled: return L"Stop indexing before deleting the active model";
            case IdDownloadBuiltinDisabled: return L"Another model download is already in progress";
            case IdInstallUpdateDisabled: return L"Stop indexing before installing an update";
            case IdDismissNotif: return L"Dismiss notification";
            case IdOpenUpdateAbout: return L"Open About to download and install this update";
            case IdStartStaleIndex: return L"Click to start indexing and dismiss";
            case IdToggleHwAccel: return L"Use GPU hardware acceleration for UI rendering (required for Liquid Glass)";
            case IdThemeChipDisabled: return L"Liquid Glass requires hardware acceleration (GPU rendering)";
            default: return nullptr;
        }
    }

    void draw_tabs(Canvas& cv, D2D1_SIZE_F sz, float strip_h, const TabLayout& layout) {
        if (!glass_active()) {
            cv.fill(D2D1::RectF(0, 0, sz.width, strip_h), with_alpha(cv.theme().surface_lowest, 0.75f));
        }
        constexpr auto tabs = tab_defs();
        std::array<D2D1_RECT_F, 4> rects; // NOLINT(cppcoreguidelines-pro-type-member-init)
        for (size_t i = 0; i < rects.size(); ++i) {
            const FlowPlacement& p = layout.placements[i];
            rects[i] = rect(PAD + p.x, 8.0f + p.y, p.width, TABS_H - 16.0f);
        }
        const float t = std::clamp(tab_anim_.value, 0.0f, 3.0f);
        const int i0 = std::clamp(static_cast<int>(std::floor(t)), 0, 3);
        const int i1 = std::clamp(i0 + 1, 0, 3);
        const float frac = t - static_cast<float>(i0);
        const bool glass_ui = is_liquid_glass(cv.theme());
        const bool dark = cv.theme().dark_mode;
        const float tab_rad = std::min(cv.theme().button_radius, 17.0f);
        for (int i = 0; i < 4; ++i) {
            const float act = std::clamp(1.0f - std::abs(t - static_cast<float>(i)), 0.0f, 1.0f);
            // Keep the hover under the sliding indicator and fade it only once the indicator covers most of the tab,
            // so clicking a hovered tab doesn't drop its hover a frame or two into the slide.
            if (const float ha = hover_alpha(tabs[i].id) * indicator_hover_fade(act); ha > 0.002f) {
                if (glass_ui) {
                    const GlassStyle h_gs = make_control_glass_style(
                        cv.theme(), tab_rad, with_alpha(cv.theme().surface_high, dark ? 0.24f : 0.38f), ha, 0.6f, 8.0f, 1.07f);
                    if (!glass_.draw_scene_glass(cv, target_, sh_.gfx, rects[i], h_gs)) {
                        cv.fill_round(rects[i], tab_rad, with_alpha(hex(0xffffff), (dark ? 0.09f : 0.34f) * ha));
                    }
                } else {
                    cv.fill_round(rects[i], tab_rad, with_alpha(cv.theme().on_surface, 0.07f * ha));
                }
            }
        }
        const D2D1_RECT_F active_tab = lerp_rect(rects[i0], rects[i1], frac);
        if (glass_ui) {
            const GlassStyle act_gs = make_control_glass_style(
                cv.theme(), tab_rad, with_alpha(cv.theme().primary, dark ? 0.32f : 0.26f), 1.0f, 0.6f, 9.0f, 1.10f);
            if (!glass_.draw_scene_glass(cv, target_, sh_.gfx, active_tab, act_gs)) {
                draw_glass_box(cv, active_tab, tab_rad,
                               with_alpha(cv.theme().primary, dark ? 0.28f : 0.22f),
                               with_alpha(cv.theme().primary, dark ? 0.65f : 0.58f));
            } else {
                cv.stroke_round(active_tab, tab_rad, with_alpha(cv.theme().primary, dark ? 0.58f : 0.52f), 1.0f);
            }
        } else {
            cv.fill_round(active_tab, tab_rad, cv.theme().primary_container);
        }
        const bool any_notifs = !sh_.notifications.empty();
        const bool has_errors = sh_.error_notification_count() > 0;
        for (int i = 0; i < 4; ++i) {
            const D2D1_RECT_F r = rects[i];
            const float act = std::clamp(1.0f - std::abs(t - static_cast<float>(i)), 0.0f, 1.0f);
            const FixedWString<64> lbl = tab_label(i);
            const float tw = cv.measure(lbl, Font::BodySemi);
            const D2D1_COLOR_F base_fg = (i == 2 && any_notifs)
                ? (has_errors ? cv.theme().error : cv.theme().amber)
                : cv.theme().on_surface_variant;
            const D2D1_COLOR_F fg = lerp_color(base_fg, cv.theme().on_primary_container, act);
            cv.icon(tabs[i].g, rect(r.left + 12.0f, r.top, 18.0f, height(r)), fg, Font::IconSmall);
            cv.text(lbl, rect(r.left + 34.0f, r.top, tw + 4.0f, height(r)), Font::BodySemi, fg);
            cv.hit(r, tabs[i].id);
        }
        cv.hline(0, sz.width, strip_h, with_alpha(cv.theme().outline_variant, 0.65f));
    }

    float draw_tab_notifications(Canvas& cv, float x, float y, float w) {
        const float lx = x + 22.0f;
        const float rw = w - 44.0f;
        const size_t total_n = sh_.notifications.size();
        const size_t err_n = sh_.error_notification_count();
        const size_t warn_n = total_n >= err_n ? total_n - err_n : 0;

        // 1. Summary & Clear All card
        {
            std::wstring caption;
            if (total_n == 0) {
                caption = L"No active errors or warnings. Indexing, search, database, and environment alerts appear here.";
            } else {
                append_to(caption, format_count(total_n), total_n == 1 ? L" active notification" : L" active notifications");
                if (err_n > 0) append_to(caption, L"  •  ", format_count(err_n), err_n == 1 ? L" error" : L" errors");
                if (warn_n > 0) append_to(caption, L"  •  ", format_count(warn_n), warn_n == 1 ? L" warning" : L" warnings");
            }
            const float test_w = button_width(cv, L"Test Notification", true, 154.0f);
            const float clear_w = total_n > 0 ? button_width(cv, L"Clear All", true, 114.0f) : 0.0f;
            const float side_w = total_n > 0 ? (test_w + 8.0f + clear_w) : test_w;
            const CardHeader hd = make_header(cv, rw, L"Notifications", cv.theme().on_surface, caption, side_w, 34.0f);
            const float h = 16.0f + hd.h + 16.0f;
            const float next_y = card_begin(cv, x, y, w, h);
            const D2D1_RECT_F side = draw_header(cv, lx, y, rw, hd);
            draw_button(cv, rect(side.left, side.top, test_w, 34.0f), glyph::warning, L"Test Notification", IdTestNotif, 0, 0);
            if (total_n > 0) {
                draw_button(cv, rect(side.left + test_w + 8.0f, side.top, clear_w, 34.0f), glyph::del, L"Clear All", IdClearAllNotifs, 0, 2);
            }
            y = next_y;
        }

        if (total_n == 0) {
            const float h = 112.0f;
            const float next_y = card_begin(cv, x, y, w, h);
            cv.icon(glyph::check, rect(lx, y + 24.0f, rw, 28.0f), cv.theme().mint, Font::Icon);
            cv.text(L"All clear", rect(lx, y + 54.0f, rw, 24.0f), Font::BodySemi, cv.theme().on_surface, Align::Center);
            cv.text(L"Everything is running without warnings or errors.", rect(lx, y + 78.0f, rw, 20.0f),
                    Font::Caption, cv.theme().outline, Align::Center);
            return next_y;
        }

        // 2. Notification cards
        for (size_t i = 0; i < total_n; ++i) {
            const Notification& n = sh_.notifications[i];
            const bool is_err = n.severity == "error";
            const bool is_info = n.severity == "info";
            const D2D1_COLOR_F col = is_err ? cv.theme().error : (is_info ? cv.theme().primary : cv.theme().amber);
            const wchar_t* sev = is_err ? L"Error" : (is_info ? L"Info" : L"Warning");
            std::wstring meta = sev;
            if (!n.source.empty()) append_to(meta, L"  •  ", n.source);
            if (n.unix_ts > 0) append_to(meta, L"  •  ", format_ago(n.unix_ts));
            if (n.count > 1) append_to(meta, L"  •  ×", format_count(n.count));

            const std::wstring title = to_wide(n.title);
            const std::wstring detail = to_wide(n.detail);
            const float text_x = lx + 30.0f;
            const float text_w = std::max(120.0f, rw - 30.0f - 40.0f);
            const float meta_h = text_height(cv, meta, Font::Caption, text_w, 18.0f);
            const float title_h = text_height(cv, title, Font::BodySemi, text_w, 22.0f);
            const float detail_h = detail.empty() ? 0.0f : text_height(cv, detail, Font::Small, text_w, 18.0f);
            const float body_h = meta_h + 2.0f + title_h + (detail_h > 0.0f ? 4.0f + detail_h : 0.0f);
            const float card_h = std::max(64.0f, 14.0f + body_h + 14.0f);

            const D2D1_RECT_F r = rect(x, y, w, card_h);
            const float nrad = cv.theme().card_radius;
            const bool is_update_notif = n.source == "Updates" && n.key == "app-update";
            const bool is_stale_notif = n.source == "Indexer" && n.key == "stale-index";
            const int card_hit_id = is_update_notif ? IdOpenUpdateAbout : (is_stale_notif ? IdStartStaleIndex : 0);
            const float card_ha = card_hit_id != 0 ? hover_alpha(card_hit_id, static_cast<int>(i)) : 0.0f;
            if (is_liquid_glass(cv.theme())) {
                const bool dark = cv.theme().dark_mode;
                const D2D1_COLOR_F glass_fill = is_err
                    ? with_alpha(cv.theme().error, 0.16f)
                    : with_alpha(lerp_color(cv.theme().surface, cv.theme().surface_high, card_ha),
                                 dark ? lerp(0.34f, 0.46f, card_ha) : lerp(0.46f, 0.58f, card_ha));
                draw_glass_box(cv, r, nrad, glass_fill,
                               with_alpha(col, is_err ? 0.55f : lerp(0.45f, 0.80f, card_ha)));
            } else {
                const D2D1_COLOR_F bg = is_err
                    ? with_alpha(cv.theme().error_container, 0.20f)
                    : with_alpha(lerp_color(cv.theme().surface, cv.theme().surface_high, card_ha), lerp(0.90f, 0.98f, card_ha));
                cv.fill_round(r, nrad, bg);
                cv.stroke_round(r, nrad, with_alpha(col, is_err ? 0.45f : lerp(0.35f, 0.75f, card_ha)));
            }
            if (card_hit_id != 0) cv.hit(r, card_hit_id, static_cast<int>(i));

            cv.icon(is_err ? glyph::warning : (is_info ? glyph::tag : glyph::warning),
                    rect(lx, y + 14.0f, 20.0f, 16.0f), col, Font::IconSmall);
            float ty = y + 14.0f;
            cv.text_wrap(meta, rect(text_x, ty, text_w, meta_h), Font::Caption, col);
            ty += meta_h + 2.0f;
            cv.text_wrap(title, rect(text_x, ty, text_w, title_h), Font::BodySemi, cv.theme().on_surface);
            if (detail_h > 0.0f) {
                ty += title_h + 4.0f;
                cv.text_wrap(detail, rect(text_x, ty, text_w, detail_h), Font::Small, cv.theme().on_surface_variant);
            }

            const D2D1_RECT_F dr = rect(lx + rw - 32.0f, y + 12.0f, 32.0f, 32.0f);
            const float ha = hover_alpha(IdDismissNotif, static_cast<int>(i));
            if (ha > 0.002f) cv.fill_round(dr, offset_radius(cv.theme().button_radius, -2.0f), with_alpha(cv.theme().on_surface, 0.10f * ha));
            cv.icon(glyph::close, dr, lerp_color(cv.theme().outline, cv.theme().on_surface, ha), Font::IconSmall);
            cv.hit(dr, IdDismissNotif, static_cast<int>(i));

            y += card_h + 10.0f;
        }
        return y;
    }

    ID2D1Bitmap1* ensure_app_icon(Canvas& cv) {
        const uint64_t epoch = sh_.gfx.epoch();
        if (app_icon_ && app_icon_epoch_ == epoch) return app_icon_.get();
        app_icon_.reset();
        app_icon_epoch_ = epoch;
        IWICImagingFactory* wic = sh_.gfx.wic();
        if (!wic || !inst_) return nullptr;
        auto* hi = static_cast<HICON>(LoadImageW(inst_, MAKEINTRESOURCEW(101), IMAGE_ICON, 128, 128, LR_DEFAULTCOLOR));
        if (!hi) hi = static_cast<HICON>(LoadImageW(inst_, MAKEINTRESOURCEW(101), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE));
        if (!hi) return nullptr;
        const wil::unique_hicon own_icon{hi};
        wil::com_ptr<IWICBitmap> wic_bmp;
        if (FAILED(wic->CreateBitmapFromHICON(own_icon.get(), &wic_bmp))) return nullptr;
        wil::com_ptr<IWICFormatConverter> conv;
        if (FAILED(wic->CreateFormatConverter(&conv))) return nullptr;
        if (FAILED(conv->Initialize(wic_bmp.get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
            return nullptr;
        }
        cv.dc()->CreateBitmapFromWicBitmap(conv.get(), nullptr, &app_icon_);
        return app_icon_.get();
    }

    float draw_tab_about(Canvas& cv, float x, float y, float w) {
        const float lx = x + 22.0f;
        const float rw = w - 44.0f;
        const std::wstring version_line = ulp::str::concat_strings(L"Version ", APP_VERSION, L"  •  by usy");
        const std::wstring ai_title = L"AI-generated codebase";
        const std::wstring ai_desc = L"All source code in usyseek was written by AI.";
        const float box_pad_x = 18.0f;
        const float box_inner_w = std::max(120.0f, rw - (box_pad_x * 2.0f));
        const float ai_title_h = text_height(cv, ai_title, Font::BodySemi, box_inner_w, 22.0f);
        const float ai_desc_h = text_height(cv, ai_desc, Font::Small, box_inner_w, 18.0f);
        const float box_h = 14.0f + ai_title_h + 4.0f + ai_desc_h + 14.0f;

        constexpr float icon_sz = 72.0f;
        const float icon_y = y + 32.0f;
        const float name_y = icon_y + icon_sz + 14.0f;
        const float ver_y = name_y + 28.0f;
        const float line_y = ver_y + 22.0f + 18.0f;
        const float box_y = line_y + 18.0f;
        const float h = (box_y + box_h + 24.0f) - y;

        const float next_y = card_begin(cv, x, y, w, h);

        const D2D1_RECT_F icon_r = cv.snap(rect(x + ((w - icon_sz) * 0.5f), icon_y, icon_sz, icon_sz));
        if (ID2D1Bitmap1* bmp = ensure_app_icon(cv)) {
            cv.bitmap(bmp, icon_r);
        } else {
            cv.icon(glyph::search, icon_r, cv.theme().primary, Font::IconLarge);
        }
        cv.text(APP_NAME, rect(lx, name_y, rw, 26.0f), Font::Title, cv.theme().on_surface, Align::Center);
        cv.text(version_line, rect(lx, ver_y, rw, 22.0f), Font::Body, cv.theme().on_surface_variant, Align::Center);
        cv.hline(lx, lx + rw, line_y, with_alpha(cv.theme().outline_variant, 0.5f));

        const D2D1_RECT_F box_r = rect(lx, box_y, rw, box_h);
        const float box_rad = offset_radius(cv.theme().card_radius, -2.0f);
        cv.fill_round(box_r, box_rad, with_alpha(cv.theme().surface_high, 0.55f));
        cv.stroke_round(box_r, box_rad, with_alpha(cv.theme().outline_variant, 0.45f));
        cv.text_wrap(ai_title, rect(lx + box_pad_x, box_y + 14.0f, box_inner_w, ai_title_h),
                     Font::BodySemi, cv.theme().on_surface, Align::Center);
        cv.text_wrap(ai_desc, rect(lx + box_pad_x, box_y + 14.0f + ai_title_h + 4.0f, box_inner_w, ai_desc_h),
                     Font::Small, cv.theme().on_surface_variant, Align::Center);
        y = next_y;

        // Updates card
        {
            const JobView upd_view = view(update_job_);
            const bool update_avail = sh_.has_update_available();
            const bool can_install = update_avail && !sh_.update_state.asset_url.empty();

            std::wstring caption;
            D2D1_COLOR_F title_col = cv.theme().on_surface;
            if (sh_.update_checking) {
                caption = L"Checking GitHub Releases…";
            } else if (update_avail) {
                overwrite_to(
                    caption,
                    L"New version ",
                    sh_.update_state.latest_tag.empty() ? "v" : "",
                    sh_.update_state.latest_tag.empty() ? sh_.update_state.latest_version : sh_.update_state.latest_tag,
                    L" is available (current: v", APP_VERSION, L").");
                title_col = cv.theme().primary;
            } else if (!sh_.update_state.last_error.empty()) {
                overwrite_to(caption, L"Last check failed: ", sh_.update_state.last_error);
                if (sh_.update_state.last_check_unix > 0) {
                    append_to(caption, L"  •  Checked ", format_ago(sh_.update_state.last_check_unix));
                }
            } else if (sh_.update_state.last_check_unix > 0) {
                overwrite_to(caption, L"Up to date  •  Last checked ", format_ago(sh_.update_state.last_check_unix));
            } else {
                caption = L"Checks github.com/usyless/usyseek/releases once every 24 hours when opened.";
            }

            const CardHeader hd = make_header(cv, rw, L"Software Updates", title_col, caption);

            Flow auto_row{12.0f, 0.0f};
            flow_text(cv, auto_row, L"Check automatically when opened (every 24h)", Font::Body, cv.theme().on_surface,
                      std::max(120.0f, rw - 56.0f), 32.0f);
            auto_row.add(44.0f, 32.0f, [&](D2D1_RECT_F r) {
                draw_switch(cv, r.right, (r.top + r.bottom) * 0.5f, sh_.settings.auto_check_updates, IdToggleAutoUpdate);
            });

            const wchar_t* check_lbl = sh_.update_checking ? L"Checking…" : L"Check Now";
            std::wstring install_lbl = L"Download & Install";
            if (update_job_.busy) {
                install_lbl = upd_view.total > 0
                    ? ulp::str::concat_strings(L"Cancel  •  ", to_fixed_wstr(upd_view.done * 100 / upd_view.total), L"%")
                    : L"Cancel";
            } else if (update_avail) {
                overwrite_to(
                    install_lbl,
                    L"Download & Install ",
                    sh_.update_state.latest_tag.empty() ? "v" : "",
                    sh_.update_state.latest_tag.empty() ? sh_.update_state.latest_version : sh_.update_state.latest_tag);
            }

            Flow actions{8.0f, 8.0f};
            actions.add(button_width(cv, check_lbl, true, 126.0f), 34.0f, [&](D2D1_RECT_F r) {
                if (sh_.update_checking || update_job_.busy) {
                    draw_disabled_button(cv, r, glyph::refresh, check_lbl, IdNone);
                } else {
                    draw_button(cv, r, glyph::refresh, check_lbl, IdCheckUpdates);
                }
            });
            if (can_install || update_job_.busy) {
                actions.add(button_width(cv, install_lbl, true, 170.0f), 34.0f, [&](D2D1_RECT_F r) {
                    if (sh_.indexer_running && !update_job_.busy) {
                        draw_disabled_button(cv, r, glyph::download, install_lbl, IdInstallUpdateDisabled);
                    } else {
                        draw_button(cv, r, update_job_.busy ? glyph::close : glyph::download, install_lbl,
                                    IdInstallUpdate, 0, update_job_.busy ? 2 : 1);
                    }
                });
            }
            actions.add(button_width(cv, L"View Releases", true, 134.0f), 34.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, glyph::open, L"View Releases", IdOpenReleaseUrl, 0, 3);
            });

            std::wstring pkg_note;
            if (update_avail && !sh_.update_state.asset_name.empty()) {
                append_to(pkg_note, L"Selected package: ", sh_.update_state.asset_name);
                if (sh_.update_state.asset_size > 0) {
                    append_to(pkg_note, L" (", format_size(sh_.update_state.asset_size), L")");
                }
                pkg_note += tar_supports_7z()
                    ? L"  •  Windows tar supports .7z"
                    : L"  •  Using .zip for Windows compatibility";
            }

            std::wstring job_note = upd_view.log;
            if (update_job_.busy && upd_view.total > 0) {
                append_to(job_note, L"  ", format_size(upd_view.done), L" / ", format_size(upd_view.total));
            }
            const bool show_bar = update_job_.busy && upd_view.total > 0;
            std::wstring notes_txt;
            if (update_avail && !sh_.update_state.release_notes.empty()) {
                notes_txt = to_wide(sh_.update_state.release_notes);
                if (notes_txt.size() > 600) {
                    notes_txt.resize(600);
                    notes_txt += L'…';
                }
            }

            const float auto_y = y + 16.0f + hd.h + 12.0f;
            const float auto_h = auto_row.height(rw);
            const float line2_y = auto_y + auto_h + 10.0f;
            const float actions_y = line2_y + 12.0f;
            const float actions_h = actions.height(rw);
            float cy = actions_y + actions_h;

            const float pkg_y = cy + 8.0f;
            const float pkg_h = pkg_note.empty() ? 0.0f : text_height(cv, pkg_note, Font::Caption, rw, 18.0f);
            if (pkg_h > 0.0f) cy = pkg_y + pkg_h;

            const float bar_y = cy + 8.0f;
            if (show_bar) cy = bar_y + 6.0f;

            const float job_y = cy + 8.0f;
            const float job_h = job_note.empty() ? 0.0f : text_height(cv, job_note, Font::Caption, rw, 18.0f);
            if (job_h > 0.0f) cy = job_y + job_h;

            const float notes_y = cy + 12.0f;
            const float notes_inner_w = std::max(120.0f, rw - 24.0f);
            const float notes_txt_h = notes_txt.empty() ? 0.0f : text_height(cv, notes_txt, Font::Small, notes_inner_w, 18.0f);
            const float notes_h = notes_txt.empty() ? 0.0f : (20.0f + notes_txt_h);
            if (notes_h > 0.0f) cy = notes_y + notes_h;

            const float uh = cy + 18.0f - y;
            const float u_next_y = card_begin(cv, x, y, w, uh);
            draw_header(cv, lx, y, rw, hd);
            auto_row.draw(lx, auto_y, rw);
            cv.hline(lx, lx + rw, line2_y, with_alpha(cv.theme().outline_variant, 0.5f));
            actions.draw(lx, actions_y, rw);
            if (pkg_h > 0.0f) {
                cv.text_wrap(pkg_note, rect(lx, pkg_y, rw, pkg_h), Font::Caption, cv.theme().on_surface_variant);
            }
            if (show_bar) {
                const float pct = std::clamp(static_cast<float>(upd_view.done) / static_cast<float>(upd_view.total), 0.0f, 1.0f);
                const D2D1_RECT_F trk = rect(lx, bar_y, rw, 6.0f);
                cv.fill_round(trk, 3.0f, with_alpha(cv.theme().outline_variant, 0.35f));
                if (pct > 0.0f) {
                    cv.fill_round(rect(lx, bar_y, std::max(6.0f, rw * pct), 6.0f), 3.0f, cv.theme().primary);
                }
            }
            if (job_h > 0.0f) {
                cv.text_wrap(job_note, rect(lx, job_y, rw, job_h), Font::Caption,
                             upd_view.failed ? cv.theme().error : cv.theme().on_surface_variant);
            }
            if (notes_h > 0.0f) {
                const D2D1_RECT_F nr = rect(lx, notes_y, rw, notes_h);
                draw_well(cv, nr, 10.0f, true);
                cv.text_wrap(notes_txt, rect(nr.left + 12.0f, nr.top + 10.0f, notes_inner_w, notes_txt_h),
                             Font::Small, cv.theme().on_surface_variant);
            }
            y = u_next_y;
        }

        return y;
    }

    // ------------------------------------------------------------------------------------------
    // Storage management cards (Indexed Databases & Downloaded Models)
    // ------------------------------------------------------------------------------------------

    struct StorageRow {
        std::wstring title;
        std::wstring subtitle;
        bool active = false;
        bool can_use = false;
        bool delete_disabled = false;
    };

    float draw_storage_list_card(Canvas& cv, float x, float y, float w, const wchar_t* title, const wchar_t* caption,
                                 const wchar_t* empty_msg, std::span<const StorageRow> rows, int refresh_id,
                                 int use_id, int delete_id, int delete_disabled_id) {
        const float lx = x + 22.0f;
        const float rw = w - 44.0f;
        const float refresh_w = button_width(cv, L"Refresh", true, 96.0f);
        const CardHeader hd = make_header(cv, rw, title, cv.theme().on_surface, caption, refresh_w, 32.0f);
        const float use_w = button_width(cv, L"Use", false, 58.0f);
        const float del_w = button_width(cv, L"Delete", true, 84.0f);
        const float badge_w = cv.measure(L"Active", Font::Caption) + 18.0f;

        storage_lay_scratch_.clear();
        storage_lay_scratch_.reserve(rows.size());
        float cy = y + 16.0f + hd.h + 10.0f;
        const float empty_h = rows.empty() ? text_height(cv, empty_msg, Font::Small, rw, 24.0f) : 0.0f;
        for (const StorageRow& r : rows) {
            const float actions_w = (r.can_use ? use_w + 8.0f : 0.0f) + del_w;
            const bool beside = (rw - 24.0f - actions_w - 12.0f) >= 210.0f;
            const float text_w = beside ? (rw - 24.0f - actions_w - 12.0f) : (rw - 24.0f);
            const float title_nat_w = cv.measure(r.title, Font::BodySemi) + 2.0f;
            const bool badge_inline = r.active && (title_nat_w + 8.0f + badge_w <= text_w);
            const float title_w = badge_inline ? title_nat_w : text_w;
            const float title_h = text_height(cv, r.title, Font::BodySemi, title_w, 20.0f);
            const float sub_h = text_height(cv, r.subtitle, Font::Caption, text_w, 16.0f);
            const float badge_extra = (r.active && !badge_inline) ? 24.0f : 0.0f;
            const float text_h = title_h + badge_extra + 2.0f + sub_h;
            const float row_h = beside ? std::max(50.0f, 16.0f + text_h) : (16.0f + text_h + 8.0f + 30.0f);
            storage_lay_scratch_.emplace_back(cy, row_h, title_w, title_h, sub_h, text_w, actions_w, beside, badge_inline);
            cy += row_h + 6.0f;
        }

        const float body_bottom = rows.empty() ? (cy + empty_h) : (cy - 6.0f);
        const float h = body_bottom + 16.0f - y;
        const float next_y = card_begin(cv, x, y, w, h);

        const D2D1_RECT_F side = draw_header(cv, lx, y, rw, hd);
        draw_button(cv, side, glyph::refresh, L"Refresh", refresh_id);

        if (rows.empty()) {
            cv.text_wrap(empty_msg, rect(lx, y + 16.0f + hd.h + 10.0f, rw, empty_h), Font::Small, cv.theme().outline);
            return next_y;
        }

        for (size_t i = 0; i < rows.size(); ++i) {
            const StorageRow& r = rows[i];
            const StorageLayoutRow& lr = storage_lay_scratch_[i];
            const D2D1_RECT_F ir = rect(lx, lr.y, rw, lr.h);
            draw_well(cv, ir, 10.0f, r.active, r.active);

            const float tx = ir.left + 12.0f;
            const float ty = ir.top + 8.0f;
            cv.text_wrap(r.title, rect(tx, ty, lr.title_w, lr.title_h), Font::BodySemi, cv.theme().on_surface);
            float sub_y = ty + lr.title_h + 2.0f;
            if (r.active) {
                const D2D1_RECT_F br = lr.badge_inline
                    ? rect(tx + lr.title_w + 8.0f, ty + std::max(0.0f, (lr.title_h - 18.0f) * 0.5f), badge_w, 18.0f)
                    : rect(tx, ty + lr.title_h + 3.0f, badge_w, 18.0f);
                if (!lr.badge_inline) sub_y += 24.0f;
                cv.fill_round(br, 9.0f, with_alpha(cv.theme().mint, 0.16f));
                cv.text(L"Active", br, Font::Caption, cv.theme().mint, Align::Center);
            }
            cv.text_wrap(r.subtitle, rect(tx, sub_y, lr.text_w, lr.sub_h), Font::Caption, cv.theme().on_surface_variant);

            float bx = lr.beside ? (ir.right - 12.0f - lr.actions_w) : tx;
            const float by = lr.beside ? (ir.top + ((lr.h - 30.0f) * 0.5f)) : (ir.bottom - 38.0f);
            const int idx = static_cast<int>(i);
            if (r.can_use) {
                draw_button(cv, rect(bx, by, use_w, 30.0f), 0, L"Use", use_id, idx, 0);
                bx += use_w + 8.0f;
            }
            if (r.delete_disabled) {
                draw_disabled_button(cv, rect(bx, by, del_w, 30.0f), glyph::del, L"Delete", delete_disabled_id, idx);
            } else {
                draw_button(cv, rect(bx, by, del_w, 30.0f), glyph::del, L"Delete", delete_id, idx, 2);
            }
        }
        return next_y;
    }

    // ------------------------------------------------------------------------------------------
    // Tab 1: Embeddings & Progress
    // ------------------------------------------------------------------------------------------

    float draw_tab_progress(Canvas& cv, float x, float y, float w) {
        // 1. Hero status card
        {
            const float lx = x + 22.0f;
            const float rw = w - 44.0f;

            const bool running = sh_.indexer_running;
            const bool stopping = running && sh_.indexer_stopping;
            const auto& d = sh_.indexer;
            const DisplayedProgress shown = displayed_progress(running, d.embedded, d.found, sh_.index_state.last_index_embedded,
                                                               sh_.index_state.last_index_found, sh_.db_count);
            const uint64_t embedded = shown.embedded;
            const uint64_t total = shown.total;

            const FixedWString<32> num_a = format_count(embedded);
            FixedWString<40> num_b{L" / "};
            num_b.append(format_count(total));
            const float wa = cv.measure(num_a, Font::Hero);
            const float wb = cv.measure(num_b, Font::Title);

            const wchar_t* status_txt = stopping ? L"Stopping…" : (running ? phase_label(d.phase) : (sh_.index_state.last_error.empty() ? L"Up to date" : L"Error"));
            D2D1_COLOR_F badge_col = running ? cv.theme().amber : (sh_.index_state.last_error.empty() ? cv.theme().mint : cv.theme().error);
            if (!running && sh_.index_state.last_index_unix == 0 && sh_.index_state.last_error.empty()) {
                status_txt = L"Never indexed";
                badge_col = cv.theme().outline;
            } else if (!running && d.phase == Phase::Stopped && sh_.index_state.last_error.empty()) {
                status_txt = L"Stopped";
                badge_col = cv.theme().amber;
            }
            const float bw = cv.measure(status_txt, Font::Caption) + 28.0f;
            const uint64_t fail_cnt = running ? d.failed : sh_.failed_files.size();
            FixedWString<48> ftxt = format_count(fail_cnt);
            ftxt.append(L" failed");
            const float fw = cv.measure(ftxt, Font::Caption) + 18.0f;

            std::wstring sub;
            D2D1_COLOR_F sub_col = cv.theme().on_surface_variant;
            if (running) {
                if (d.rate > 0.05f) {
                    append_to(sub, to_fixed_wstr(d.rate, 1), L" files/s");
                    if (d.todo > d.processed) {
                        const auto rem_ms = static_cast<uint64_t>(static_cast<double>(d.todo - d.processed) / d.rate * 1000.0);
                        append_to(sub, L"  •  ETA ", format_duration_ms(rem_ms));
                    }
                }
                if (d.device[0]) {
                    if (!sub.empty()) sub += L"  •  ";
                    sub += d.device.data();
                }
                if (d.batch) append_to(sub, L" (batch ", to_fixed_wstr(d.batch), L")");
            } else if (!sh_.index_state.last_error.empty()) {
                sub = to_wide(sh_.index_state.last_error);
            } else {
                sub = ulp::str::concat_strings(L"Last indexed ", format_ago(sh_.index_state.last_index_unix));
                sub_col = index_age_color(cv.theme(), sh_.index_state.last_index_unix, unix_now());
            }

            float pct = total > 0 ? static_cast<float>(embedded) / static_cast<float>(total) : (running ? 0.05f : 0.0f);
            pct = std::clamp(pct, 0.0f, 1.0f);
            FixedWString<32> pbuf = to_fixed_wstr<32>(pct * 100.0f, 1);
            pbuf.append(L"% completed");
            const std::wstring cur = stopping ? std::wstring{L"Stopping indexer — finishing current batch…"}
                                   : (running && d.current[0] ? ulp::str::concat_strings(L"Processing: ", d.current.data())
                                   : (running && d.message[0] ? std::wstring{d.message.data()} : std::wstring{L"On-demand scanner idle — zero background GPU/RAM usage"}));
            const bool db_paused = sh_.engine.db_paused_for_indexing();
            const bool db_loading = sh_.engine.db_loading() && !sh_.test_mode;
            const bool db_disconnected = !sh_.engine.db_ready() && !sh_.test_mode;
            const std::wstring db_info = concat_wide(
                L"Qdrant Edge collection: ", sh_.settings.model_name,
                db_paused ? L"  •  Unavailable while indexing"
                          : (db_loading ? L"  •  Loading…"
                                        : (db_disconnected ? L"  •  Disconnected" : L"")));

            const wchar_t* label = L"LOCAL MEDIA EMBEDDING STATUS";
            const float label_h = text_height(cv, label, Font::Label, rw, 16.0f);

            Flow numbers{0.0f, 0.0f};
            numbers.add(wa + 4.0f, 40.0f, [&](D2D1_RECT_F r) {
                cv.text(num_a, rect(r.left, r.top, width(r), 40.0f), Font::Hero, cv.theme().on_surface);
            });
            numbers.add(wb + 8.0f, 40.0f, [&](D2D1_RECT_F r) {
                cv.text(num_b, rect(r.left, r.top + 8.0f, width(r), 32.0f), Font::Title, cv.theme().outline);
            });
            numbers.add(cv.measure(L"files embedded", Font::Body) + 4.0f, 40.0f, [&](D2D1_RECT_F r) {
                cv.text(L"files embedded", rect(r.left, r.top + 12.0f, width(r), 28.0f), Font::Body, cv.theme().on_surface_variant);
            });

            const wchar_t* start_label = stopping ? L"Stopping…" : (running ? L"Stop Indexing" : L"Start Indexing");
            Flow headline{16.0f, 8.0f};
            headline.add_group(numbers, rw, true);
            headline.add(button_width(cv, start_label, true, 156.0f), 40.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, running ? glyph::pause : glyph::play, start_label, IdToggleIndex, 0, running ? 2 : 1);
            });

            Flow status{12.0f, 6.0f};
            status.add(bw, 22.0f, [&](D2D1_RECT_F br) {
                cv.fill_round(br, 11.0f, with_alpha(badge_col, 0.15f));
                cv.fill_circle({.x = br.left + 11.0f, .y = br.top + 11.0f}, 3.5f, badge_col);
                cv.text(status_txt, rect(br.left + 20.0f, br.top, bw - 22.0f, 22.0f), Font::Caption, badge_col);
            });
            if (fail_cnt > 0) {
                status.add(fw, 22.0f, [&](D2D1_RECT_F fr) {
                    cv.fill_round(fr, 11.0f, with_alpha(cv.theme().error, 0.14f));
                    cv.text(ftxt, fr, Font::Caption, cv.theme().error, Align::Center);
                });
            }
            flow_text(cv, status, sub, Font::Caption, sub_col, rw, 22.0f);

            Flow progress_text{8.0f, 4.0f};
            flow_text(cv, progress_text, pbuf, Font::Caption, cv.theme().outline, rw, 20.0f);
            flow_text(cv, progress_text, cur, Font::MonoSmall, stopping ? cv.theme().amber : cv.theme().on_surface_variant, rw, 20.0f, true, Align::Right);

            Flow database{8.0f, 8.0f};
            flow_text(cv, database, db_info, Font::Caption, db_paused ? cv.theme().amber : (db_disconnected ? cv.theme().error : cv.theme().outline), rw, 32.0f, true);
            database.add(button_width(cv, L"Clear Database", true, 130.0f), 32.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, glyph::del, L"Clear Database", IdClearDatabase, 0, 2);
            });

            const float headline_y = y + 16.0f + label_h + 2.0f;
            const float status_y = headline_y + headline.height(rw) + 8.0f;
            const float track_y = status_y + status.height(rw) + 12.0f;
            const float progress_y = track_y + 16.0f;
            const float database_line_y = progress_y + progress_text.height(rw) + 10.0f;
            const float database_y = database_line_y + 11.0f;
            const float h = database_y + database.height(rw) + 11.0f - y;
            const float next_y = card_begin(cv, x, y, w, h);

            cv.text_wrap(label, rect(lx, y + 16.0f, rw, label_h), Font::Label, cv.theme().primary);
            headline.draw(lx, headline_y, rw);
            status.draw(lx, status_y, rw);

            const D2D1_RECT_F track = rect(lx, track_y, rw, 8.0f);
            if (is_liquid_glass(cv.theme())) {
                draw_glass_box(cv, track, 4.0f,
                               with_alpha(cv.theme().surface_high, cv.theme().dark_mode ? 0.30f : 0.42f),
                               with_alpha(hex(0xffffff), cv.theme().dark_mode ? 0.16f : 0.52f), 1.0f, 0.0f);
            } else {
                cv.fill_round(track, 4.0f, cv.theme().surface_highest);
            }
            if (pct > 0.0f) {
                cv.fill_round(rect(track.left, track.top, std::max(8.0f, width(track) * pct), 8.0f), 4.0f, running ? cv.theme().amber : cv.theme().primary);
            }
            progress_text.draw(lx, progress_y, rw);

            cv.hline(lx, lx + rw, database_line_y, with_alpha(cv.theme().outline_variant, 0.5f));
            database.draw(lx, database_y, rw);
            y = next_y;
        }

        // 1b. Failed files card (shown when decode/embed failures exist)
        if (!sh_.failed_files.empty()) {
            const float lx = x + 22.0f;
            const float rw = w - 44.0f;
            const size_t show_n = std::min<size_t>(sh_.failed_files.size(), 6);
            const bool stacked = rw < 560.0f;
            const float path_x = 32.0f;
            const float path_w = stacked ? rw - 40.0f : (rw * 0.64f) - path_x - 4.0f;
            const float reason_x = stacked ? path_x : rw * 0.64f;
            const float reason_w = stacked ? rw - 40.0f : (rw * 0.36f) - 10.0f;

            const std::wstring title = ulp::str::concat_strings(L"Failed Media Files (", format_count(sh_.failed_files.size()), L")");
            const CardHeader hd = make_header(cv, rw, title, cv.theme().error,
                                              L"Skipped until modified — click a file to reveal in Explorer, or retry all", 266.0f, 32.0f);

            struct FailedRow {
                std::wstring label;
                float y;
                float h;
                float content_h;
                float path_h;
                float reason_h;
            };
            std::vector<FailedRow> rows;
            rows.reserve(show_n);
            float cy = y + 16.0f + hd.h + 10.0f;
            for (size_t i = 0; i < show_n; ++i) {
                const auto& ff = sh_.failed_files[i];
                FailedRow row{.label = ff.path.empty() ? ulp::str::concat_strings(L"ID ", to_fixed_wstr(ff.id)) : ff.path, .y = cy};
                row.path_h = cv.measure_height(row.label, Font::MonoSmall, path_w);
                row.reason_h = cv.measure_height(ff.reason, Font::Caption, reason_w);
                row.content_h = stacked ? row.path_h + (row.reason_h > 0.0f ? 2.0f + row.reason_h : 0.0f) : std::max(row.path_h, row.reason_h);
                row.h = std::max(32.0f, row.content_h + 12.0f);
                rows.push_back(std::move(row));
                cy += rows.back().h + 4.0f;
            }
            const bool has_more = sh_.failed_files.size() > show_n;
            const std::wstring more = has_more
                ? ulp::str::concat_strings(L"+ ", format_count(sh_.failed_files.size() - show_n), L" more in ", failed_path(sh_.settings.model_name).filename().wstring())
                : std::wstring{};
            const float more_h = has_more ? text_height(cv, more, Font::Caption, rw, 20.0f) : 0.0f;
            const float list_bottom = has_more ? cy + more_h : cy - 4.0f;
            const float h = list_bottom + 16.0f - y;
            const float next_y = card_begin(cv, x, y, w, h);

            const D2D1_RECT_F side = draw_header(cv, lx, y, rw, hd);
            draw_button(cv, rect(side.left, side.top, 126.0f, 32.0f), glyph::open, L"Open Log File", IdOpenFailedLog);
            const D2D1_RECT_F retry_r = rect(side.left + 134.0f, side.top, 132.0f, 32.0f);
            if (sh_.indexer_running) {
                const float rrad = std::min(cv.theme().button_radius, height(retry_r) * 0.5f);
                cv.fill_round(retry_r, rrad, with_alpha(cv.theme().surface_high, 0.45f));
                cv.stroke_round(retry_r, rrad, with_alpha(cv.theme().outline_variant, 0.40f));
                const float tw = cv.measure(L"Retry Failed", Font::SmallSemi);
                const float total = 24.0f + tw;
                const float sx = retry_r.left + ((width(retry_r) - total) * 0.5f);
                const D2D1_COLOR_F dfg = with_alpha(cv.theme().on_surface_variant, 0.45f);
                cv.icon(glyph::refresh, rect(sx, retry_r.top, 18.0f, height(retry_r)), dfg, Font::IconSmall);
                cv.text(L"Retry Failed", rect(sx + 24.0f, retry_r.top, tw + 4.0f, height(retry_r)), Font::SmallSemi, dfg);
                cv.hit(retry_r, IdClearFailedDisabled);
            } else {
                draw_button(cv, retry_r, glyph::refresh, L"Retry Failed", IdClearFailed);
            }

            for (size_t i = 0; i < rows.size(); ++i) {
                const auto& ff = sh_.failed_files[i];
                const FailedRow& row = rows[i];
                const D2D1_RECT_F ir = rect(lx, row.y, rw, row.h);
                const float ha = ff.path.empty() ? 0.0f : hover_alpha(IdFailedRow, static_cast<int>(i));
                draw_well(cv, ir, 8.0f, false, false, false, ha);
                cv.icon(glyph::warning, rect(ir.left + 8.0f, ir.top, 20.0f, row.h), cv.theme().error, Font::IconSmall);
                const float content_top = ir.top + ((row.h - row.content_h) * 0.5f);
                const float path_y = stacked ? content_top : ir.top + ((row.h - row.path_h) * 0.5f);
                cv.text_wrap(row.label, rect(ir.left + path_x, path_y, path_w, row.path_h), Font::MonoSmall, cv.theme().on_surface);
                const float reason_y = stacked ? content_top + row.path_h + 2.0f : ir.top + ((row.h - row.reason_h) * 0.5f);
                const float reason_h = stacked ? row.content_h - row.path_h - 2.0f : row.reason_h;
                cv.text_wrap(ff.reason, rect(ir.left + reason_x, reason_y, reason_w, reason_h), Font::Caption, cv.theme().outline, stacked ? Align::Left : Align::Right);
                if (!ff.path.empty()) cv.hit(ir, IdFailedRow, static_cast<int>(i));
            }
            if (has_more) {
                cv.text_wrap(more, rect(lx, cy, rw, more_h), Font::Caption, cv.theme().outline);
            }
            y = next_y;
        }

        // 1c. Indexed Databases card
        {
            std::vector<StorageRow> rows;
            rows.reserve(db_collections_.size());
            for (const DbCollectionInfo& col : db_collections_) {
                const bool is_active = col.name == sh_.settings.model_name;
                const auto mit = std::ranges::find_if(downloaded_models_,
                                                      [&](const ModelStorageInfo& m) { return m.name == col.name && m.weights; });
                std::wstring sub = col.count
                    ? ulp::str::concat_strings(format_count(*col.count), *col.count == 1 ? L" file" : L" files")
                    : (sh_.indexer_running ? L"Counts paused while indexing" : L"Count unavailable");
                append_to(sub, L"  •  ", format_size(col.bytes));
                if (mit == downloaded_models_.end()) sub += L"  •  Weights not downloaded";
                rows.push_back({
                    .title = to_wide(col.name),
                    .subtitle = std::move(sub),
                    .active = is_active,
                    .can_use = !is_active,
                    .delete_disabled = sh_.indexer_running,
                });
            }
            y = draw_storage_list_card(
                cv, x, y, w, L"Indexed Databases (Qdrant Edge)",
                L"Per-model collections in data\\qdrant_edge — switch to search or delete unused databases",
                L"No Qdrant Edge collections found on disk yet.", rows,
                IdRefreshDbs, IdUseDbModel, IdDeleteDb, IdDeleteDbDisabled);
        }

        // 1d. Tag Backup & Sync (SQLite) card
        {
            const float lx = x + 22.0f;
            const float rw = w - 44.0f;
            const bool prune_disabled = sh_.indexer_running || prune_checking_;
            const std::wstring prune_lbl = prune_checking_ ? L"Checking…" : L"Prune Missing Tags";
            const float prune_w = button_width(cv, prune_lbl, true, 162.0f);
            const CardHeader hd = make_header(cv, rw, L"Tag Backup & Sync", cv.theme().on_surface,
                                              L"Shared SQLite tag store (data\\tags.db) — tags are copied automatically when indexing with any model",
                                              prune_w, 32.0f);
            const TagStoreStats& ts = sh_.tag_store_stats;
            const std::wstring summary = ts.file_count > 0
                ? ulp::str::concat_strings(
                      format_count(ts.file_count), ts.file_count == 1 ? L" tagged file" : L" tagged files",
                      L"  •  ", format_count(ts.tag_count), ts.tag_count == 1 ? L" tag" : L" tags",
                      L"  •  ", format_size(ts.bytes))
                : L"No tags stored in data\\tags.db yet — tags are saved as you tag media or backfill on startup.";
            const float sum_y = y + 16.0f + hd.h + 10.0f;
            const float sum_h = text_height(cv, summary, Font::Caption, rw, 18.0f);
            const float h = sum_y + sum_h + 16.0f - y;
            const float next_y = card_begin(cv, x, y, w, h);

            const D2D1_RECT_F side = draw_header(cv, lx, y, rw, hd);
            if (prune_disabled) {
                draw_disabled_button(cv, side, glyph::del, prune_lbl, IdPruneMissingTagsDisabled);
            } else {
                draw_button(cv, side, glyph::del, prune_lbl, IdPruneMissingTags, 0, 2);
            }
            cv.text_wrap(summary, rect(lx, sum_y, rw, sum_h), Font::Caption, cv.theme().on_surface_variant);
            y = next_y;
        }

        // 2. Indexing Scope Card
        {
            const bool custom = !sh_.settings.whole_pc;
            const size_t inc_n = sh_.settings.include_dirs.size();
            const float lx = x + 22.0f;
            const float rw = w - 44.0f;

            const CardHeader hd = make_header(cv, rw, L"Indexing Scope", cv.theme().on_surface,
                                              L"Scan the whole PC with Voidtools Everything, or restrict indexing to specific folders");

            struct Radio {
                bool on;
                const wchar_t* title;
                const wchar_t* desc;
                int id;
            };
            const std::array<Radio, 2> radios = {{
                {.on = sh_.settings.whole_pc, .title = L"Include the whole PC", .desc = L"All local fixed drives (minus exclusions)", .id = IdScopeAll},
                {.on = !sh_.settings.whole_pc, .title = L"Specify directories to include", .desc = L"Only scan the folders listed below", .id = IdScopeCustom},
            },};
            constexpr float radio_min_w = 300.0f;
            const float radio_h = std::max(radio_height(cv, radio_min_w, radios[0].title, radios[0].desc),
                                           radio_height(cv, radio_min_w, radios[1].title, radios[1].desc));
            Flow radio_flow{12.0f, 8.0f};
            for (const Radio& radio : radios) {
                radio_flow.add(radio_min_w, radio_h, [&, radio](D2D1_RECT_F r) {
                    draw_radio(cv, r, radio.on, radio.title, radio.desc, radio.id);
                }, true);
            }

            Flow include_head{8.0f, 8.0f};
            flow_text(cv, include_head, L"INCLUDED FOLDERS", Font::Label, cv.theme().primary, rw, 30.0f, true);
            include_head.add(button_width(cv, L"Add Directory", true, 134.0f), 30.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, glyph::add, L"Add Directory", IdAddInclude);
            });

            const bool show_include_filter = inc_n > 0 || !include_filter_field_.text.empty();
            const std::wstring include_query = trim(include_filter_field_.text);
            const wchar_t* empty_msg = L"No folders added yet — click Add Directory to choose folders to scan";
            const wchar_t* no_match_msg = L"No included folders match the filter";
            const float empty_h = std::max(34.0f, 14.0f + cv.measure_height(inc_n == 0 ? empty_msg : no_match_msg, Font::Small, rw - 24.0f));
            struct IncludeRow {
                std::wstring path;
                int index;
                float y;
                float h;
            };
            std::vector<IncludeRow> include_rows;

            float cy = y + 16.0f + hd.h + 10.0f;
            const float radios_y = cy;
            cy += radio_flow.height(rw) + 12.0f;
            const float include_head_y = cy;
            float include_filter_y = 0.0f;
            float empty_y = 0.0f;
            float include_error_y = 0.0f;
            float include_error_h = 0.0f;
            if (custom) {
                cy += include_head.height(rw) + 8.0f;
                if (!include_error_.empty()) {
                    include_error_y = cy;
                    include_error_h = error_row_height(cv, include_error_, rw);
                    cy += include_error_h + 8.0f;
                }
                if (show_include_filter) {
                    include_filter_y = cy;
                    cy += 32.0f + 8.0f;
                }
                include_rows.reserve(inc_n);
                for (size_t i = 0; i < inc_n; ++i) {
                    std::wstring p = to_wide(sh_.settings.include_dirs[i]);
                    if (!matches_path_filter(p, include_query)) continue;
                    const float rh = mono_row_height(cv, p, rw - 72.0f, 34.0f);
                    include_rows.emplace_back(std::move(p), static_cast<int>(i), cy, rh);
                    cy += rh + 4.0f;
                }
                if (include_rows.empty()) {
                    empty_y = cy;
                    cy += empty_h + 4.0f;
                }
                cy += 8.0f;
            }
            const float line_y = cy;
            cy += 12.0f;

            FixedWString<40> min_lbl{L"Min size: "};
            min_lbl.append(to_fixed_wstr(sh_.settings.min_file_kb));
            min_lbl.append(L" KB");
            Flow media{8.0f, 8.0f};
            media.add(button_width(cv, L"Images", true, 108.0f), 32.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, glyph::photo, L"Images", IdToggleImages, 0, sh_.settings.index_images ? 1 : 0);
            });
            media.add(button_width(cv, L"Videos", true, 108.0f), 32.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, glyph::video, L"Videos", IdToggleVideos, 0, sh_.settings.index_videos ? 1 : 0);
            });
            media.add(0.0f, 32.0f, [](D2D1_RECT_F) {}, true);
            media.add(button_width(cv, min_lbl, false, 136.0f), 32.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, 0, min_lbl, IdMinKbStep);
            });
            const float media_y = cy;
            cy += media.height(rw) + 10.0f;

            const wchar_t* limits_note = L"Click Min size to cycle minimum file size threshold. Videos are embedded by averaging keyframes.";
            const float limits_note_h = text_height(cv, limits_note, Font::Caption, rw, 18.0f);
            const float limits_note_y = cy;
            cy += limits_note_h + 10.0f;

            const float reminder_line_y = cy;
            cy += 12.0f;

            Flow reminder{8.0f, 8.0f};
            flow_text(cv, reminder, L"Remind to re-index after", Font::SmallSemi, cv.theme().on_surface_variant, rw, 32.0f);
            reminder.add(68.0f, 32.0f, [&](D2D1_RECT_F fr) {
                draw_well(cv, fr, 8.0f, true, active_field_ == &stale_notify_field_);
                stale_notify_field_.draw(cv, inset(fr, 8.0f, 2.0f), Font::Mono, cv.theme().on_surface, cv.theme().outline);
                cv.hit(fr, IdStaleNotifyField);
            });
            flow_text(cv, reminder, L"days   •   Repeat every", Font::SmallSemi, cv.theme().on_surface_variant, rw, 32.0f);
            reminder.add(68.0f, 32.0f, [&](D2D1_RECT_F fr) {
                draw_well(cv, fr, 8.0f, true, active_field_ == &stale_repeat_field_);
                stale_repeat_field_.draw(cv, inset(fr, 8.0f, 2.0f), Font::Mono, cv.theme().on_surface, cv.theme().outline);
                cv.hit(fr, IdStaleRepeatField);
            });
            flow_text(cv, reminder, L"days", Font::SmallSemi, cv.theme().on_surface_variant, rw, 32.0f);
            const float reminder_y = cy;
            cy += reminder.height(rw) + 8.0f;

            const wchar_t* reminder_note = L"Set remind days to 0 to disable stale-index notifications, or repeat days to 0 to notify once per cycle.";
            const float reminder_note_h = text_height(cv, reminder_note, Font::Caption, rw, 18.0f);
            const float reminder_note_y = cy;
            const float h = cy + reminder_note_h + 16.0f - y;
            const float next_y = card_begin(cv, x, y, w, h);

            draw_header(cv, lx, y, rw, hd);
            radio_flow.draw(lx, radios_y, rw);

            if (custom) {
                include_head.draw(lx, include_head_y, rw);
                if (!include_error_.empty()) {
                    draw_error_row(cv, include_error_, lx, include_error_y, rw, include_error_h);
                }
                if (show_include_filter) {
                    draw_filter_box(cv, rect(lx, include_filter_y, rw, 32.0f), include_filter_field_,
                                    IdIncludeFilterField, IdClearIncludeFilter, include_rows.size(), inc_n);
                }
                if (include_rows.empty()) {
                    const D2D1_RECT_F er = rect(lx, empty_y, rw, empty_h);
                    draw_well(cv, er, 8.0f);
                    text_middle(cv, inc_n == 0 ? empty_msg : no_match_msg, inset(er, 12.0f, 0.0f), Font::Small, cv.theme().outline);
                }
                for (const IncludeRow& row : include_rows) {
                    const D2D1_RECT_F ir = rect(lx, row.y, rw, row.h);
                    draw_well(cv, ir, 8.0f);
                    cv.icon(glyph::folder, rect(ir.left + 8.0f, ir.top, 22.0f, row.h), cv.theme().primary, Font::IconSmall);
                    text_middle(cv, row.path, rect(ir.left + 34.0f, ir.top, rw - 72.0f, row.h), Font::MonoSmall, cv.theme().on_surface);
                    draw_button(cv, rect(ir.right - 32.0f, ir.top + ((row.h - 28.0f) * 0.5f), 28.0f, 28.0f), glyph::remove, L"", IdRemoveInclude, row.index, 3);
                }
            }

            cv.hline(lx, lx + rw, line_y, with_alpha(cv.theme().outline_variant, 0.5f));
            media.draw(lx, media_y, rw);
            cv.text_wrap(limits_note, rect(lx, limits_note_y, rw, limits_note_h), Font::Caption, cv.theme().outline);
            cv.hline(lx, lx + rw, reminder_line_y, with_alpha(cv.theme().outline_variant, 0.5f));
            reminder.draw(lx, reminder_y, rw);
            cv.text_wrap(reminder_note, rect(lx, reminder_note_y, rw, reminder_note_h), Font::Caption, cv.theme().outline);
            y = next_y;
        }

        // 3. Excluded Directories Card (always visible)
        {
            const auto& locked = locked_excludes();
            const bool show_exclude_error = !exclude_error_.empty() && exclude_field_.text == exclude_error_for_text_;
            const float lx = x + 22.0f;
            const float rw = w - 44.0f;

            const CardHeader hd = make_header(cv, rw, L"Excluded Directories & Patterns", cv.theme().on_surface,
                                              L"Skipped in both Whole PC and Custom Folder modes", 142.0f, 32.0f);

            Flow input{8.0f, 8.0f};
            input.add(180.0f, 34.0f, [&](D2D1_RECT_F fr) {
                draw_well(cv, fr, 8.0f, true, active_field_ == &exclude_field_);
                exclude_field_.draw(cv, inset(fr, 10.0f, 2.0f), Font::Mono, cv.theme().on_surface, cv.theme().outline);
                cv.hit(fr, IdExcludeField);
            }, true);
            input.add(button_width(cv, L"Add Rule", true, 100.0f), 34.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, glyph::add, L"Add Rule", IdAddExcludePattern);
            });

            struct ExcludeRow {
                std::wstring text;
                std::wstring tag;
                bool locked;
                int index;
                float y;
                float h;
            };
            const size_t total_excludes = locked.size() + sh_.settings.exclude_dirs.size();
            const std::wstring exclude_query = trim(exclude_filter_field_.text);
            const bool show_exclude_filter = total_excludes > 0 || !exclude_filter_field_.text.empty();
            std::vector<ExcludeRow> rows;
            rows.reserve(total_excludes);
            for (const auto& sys : locked) {
                if (!matches_path_filter(sys, exclude_query)) continue;
                rows.emplace_back(sys, L"System", true, 0, 0.0f, 0.0f);
            }
            for (size_t i = 0; i < sh_.settings.exclude_dirs.size(); ++i) {
                std::wstring wex = to_wide(sh_.settings.exclude_dirs[i]);
                if (!matches_path_filter(wex, exclude_query)) continue;
                const bool is_pat = wex.contains(L'*') || wex.size() < 2 || wex[1] != L':';
                rows.emplace_back(std::move(wex), is_pat ? L"Pattern" : L"Folder", false, static_cast<int>(i), 0.0f, 0.0f);
            }

            const float input_y = y + 16.0f + hd.h + 10.0f;
            const float input_h = input.height(rw);
            const float error_y = input_y + input_h + 4.0f;
            const float error_h = show_exclude_error ? error_row_height(cv, exclude_error_, rw) : 0.0f;
            float cy = input_y + input_h + 10.0f + (show_exclude_error ? error_h + 2.0f : 0.0f);
            const float exclude_filter_y = cy;
            if (show_exclude_filter) {
                cy += 32.0f + 8.0f;
            }
            const wchar_t* no_exclude_match_msg = L"No excluded directories or patterns match the filter";
            const float no_exclude_match_h = std::max(32.0f, 14.0f + cv.measure_height(no_exclude_match_msg, Font::Small, rw - 24.0f));
            const float no_exclude_match_y = cy;
            if (rows.empty() && !exclude_query.empty()) {
                cy += no_exclude_match_h + 4.0f;
            }
            for (ExcludeRow& row : rows) {
                row.y = cy;
                row.h = mono_row_height(cv, row.text, rw - 120.0f, 32.0f);
                cy += row.h + 4.0f;
            }
            const float h = (rows.empty() && exclude_query.empty() ? cy : cy - 4.0f) + 16.0f - y;
            const float next_y = card_begin(cv, x, y, w, h);

            const D2D1_RECT_F side = draw_header(cv, lx, y, rw, hd);
            draw_button(cv, side, glyph::folder, L"Add Folder…", IdAddExcludeFolder);

            input.draw(lx, input_y, rw);
            if (show_exclude_error) {
                draw_error_row(cv, exclude_error_, lx, error_y, rw, error_h);
            }
            if (show_exclude_filter) {
                draw_filter_box(cv, rect(lx, exclude_filter_y, rw, 32.0f), exclude_filter_field_,
                                IdExcludeFilterField, IdClearExcludeFilter, rows.size(), total_excludes);
            }
            if (rows.empty() && !exclude_query.empty()) {
                const D2D1_RECT_F er = rect(lx, no_exclude_match_y, rw, no_exclude_match_h);
                draw_well(cv, er, 8.0f);
                text_middle(cv, no_exclude_match_msg, inset(er, 12.0f, 0.0f), Font::Small, cv.theme().outline);
            }

            for (const ExcludeRow& row : rows) {
                const D2D1_RECT_F ir = rect(lx, row.y, rw, row.h);
                draw_well(cv, ir, 8.0f, false, false, row.locked);
                cv.icon(glyph::block, rect(ir.left + 8.0f, ir.top, 20.0f, row.h), row.locked ? cv.theme().outline : cv.theme().error, Font::IconSmall);
                text_middle(cv, row.text, rect(ir.left + 32.0f, ir.top, rw - 120.0f, row.h), Font::MonoSmall, row.locked ? cv.theme().outline : cv.theme().on_surface);
                cv.text(row.tag, rect(ir.right - 92.0f, ir.top, 56.0f, row.h), Font::Caption, row.locked ? cv.theme().outline : cv.theme().on_surface_variant, Align::Right);
                if (row.locked) {
                    const D2D1_RECT_F lr = rect(ir.right - 30.0f, ir.top, 24.0f, row.h);
                    cv.icon(glyph::lock, lr, cv.theme().outline, Font::IconSmall);
                    cv.hit(lr, IdLockedExclude, row.index);
                } else {
                    draw_button(cv, rect(ir.right - 32.0f, ir.top + ((row.h - 28.0f) * 0.5f), 28.0f, 28.0f), glyph::remove, L"", IdRemoveExclude, row.index, 3);
                }
            }
            y = next_y;
        }
        return y;
    }

    // ------------------------------------------------------------------------------------------
    // Tab 2: Application & Venv Settings
    // ------------------------------------------------------------------------------------------

    float draw_tab_settings(Canvas& cv, float x, float y, float w) {
        // 0. Appearance & Theme card
        {
            const float lx = x + 22.0f;
            const float rw = w - 44.0f;
            const CardHeader hd = make_header(cv, rw, L"Appearance & Theme", cv.theme().on_surface,
                                              L"Built-in palettes, Windows light/dark & accent sync, and custom JSON themes");

            const auto& entries = sh_.themes.entries();
            const std::string& active_id = sh_.theme.id;
            const ThemeEntry* active_entry = sh_.themes.find(active_id);
            const bool glass_ok = sh_.liquid_glass_allowed();
            Flow chips{8.0f, 8.0f};
            for (size_t i = 0; i < entries.size(); ++i) {
                const ThemeEntry& te = entries[i];
                const float chip_w = cv.measure(te.name_w, Font::SmallSemi) + 38.0f;
                const bool disabled = te.is_liquid_glass && !glass_ok;
                const bool on = !disabled && te.id == active_id;
                chips.add(chip_w, 32.0f, [&, i, on, disabled](D2D1_RECT_F r) {
                    draw_theme_chip(cv, r, entries[i], on, static_cast<int>(i), disabled);
                });
            }

            Flow hw_row{12.0f, 0.0f};
            flow_text(cv, hw_row, L"Hardware acceleration (GPU rendering)", Font::Body, cv.theme().on_surface, rw - 56.0f, 32.0f);
            hw_row.add(44.0f, 32.0f, [&](D2D1_RECT_F r) {
                draw_switch(cv, r.right, (r.top + r.bottom) * 0.5f, sh_.settings.hardware_acceleration, IdToggleHwAccel);
            });
            const std::wstring_view glass_note = !sh_.settings.hardware_acceleration
                ? std::wstring_view{L"Liquid Glass themes require hardware acceleration and are disabled while it is off."}
                : (!glass_ok
                       ? std::wstring_view{L"Hardware GPU rendering is unavailable (using WARP software fallback) — Liquid Glass is disabled."}
                       : std::wstring_view{});
            const float glass_note_h = glass_note.empty() ? 0.0f : text_height(cv, glass_note, Font::Caption, rw, 16.0f);

            Flow theme_actions{8.0f, 8.0f};
            const float new_w = button_width(cv, L"New Theme", true, 118.0f);
            theme_actions.add(new_w, 32.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, glyph::add, L"New Theme", IdNewTheme, 0, 1);
            });
            if (active_entry) {
                const float dup_w = button_width(cv, L"Duplicate", true, 108.0f);
                theme_actions.add(dup_w, 32.0f, [&](D2D1_RECT_F r) {
                    draw_button(cv, r, glyph::copy, L"Duplicate", IdDuplicateTheme);
                });
                if (active_entry->custom && !is_example_theme_entry(*active_entry)) {
                    const float edit_w = button_width(cv, L"Edit Theme", true, 112.0f);
                    theme_actions.add(edit_w, 32.0f, [&](D2D1_RECT_F r) {
                        draw_button(cv, r, glyph::settings, L"Edit Theme", IdEditTheme);
                    });
                }
            }

            const std::wstring& tdir = themes_dir().native();
            const float open_w = button_width(cv, L"Open Folder", true, 122.0f);
            const float reload_w = button_width(cv, L"Reload", true, 92.0f);
            const float btns_w = open_w + 8.0f + reload_w;
            const bool dir_beside = rw - btns_w - 8.0f >= 200.0f;
            const float dir_w = dir_beside ? rw - btns_w - 8.0f : rw;
            const float dir_h = mono_row_height(cv, tdir, dir_w - 20.0f, 32.0f);
            Flow dir_row{8.0f, 8.0f};
            dir_row.add(dir_w, dir_h, [&](D2D1_RECT_F dr) {
                draw_well(cv, dr, 8.0f);
                text_middle(cv, tdir, inset(dr, 10.0f, 0.0f), Font::MonoSmall, cv.theme().on_surface_variant);
            });
            dir_row.add(open_w, 32.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, glyph::folder, L"Open Folder", IdOpenThemesDir);
            });
            dir_row.add(reload_w, 32.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, glyph::refresh, L"Reload", IdReloadThemes);
            });

            const float chips_y = y + 16.0f + hd.h + 12.0f;
            const float actions_y = chips_y + chips.height(rw) + 10.0f;
            const float dir_y = actions_y + theme_actions.height(rw) + 12.0f;
            const float hw_line_y = dir_y + dir_row.height(rw) + 12.0f;
            const float hw_y = hw_line_y + 10.0f;
            const float hw_h = hw_row.height(rw);
            const float glass_note_y = hw_y + hw_h + 4.0f;
            const float h = (glass_note_h > 0.0f ? glass_note_y + glass_note_h : hw_y + hw_h) + 16.0f - y;
            const float next_y = card_begin(cv, x, y, w, h);

            draw_header(cv, lx, y, rw, hd);
            chips.draw(lx, chips_y, rw);
            theme_actions.draw(lx, actions_y, rw);
            dir_row.draw(lx, dir_y, rw);
            cv.hline(lx, lx + rw, hw_line_y, with_alpha(cv.theme().outline_variant, 0.5f));
            hw_row.draw(lx, hw_y, rw);
            if (glass_note_h > 0.0f) {
                cv.text_wrap(glass_note, rect(lx, glass_note_y, rw, glass_note_h), Font::Caption, cv.theme().on_surface_variant);
            }
            y = next_y;
        }

        // 1. Keybind & Pill behaviour card
        {
            const float lx = x + 22.0f;
            const float rw = w - 44.0f;

            const CardHeader hd = make_header(cv, rw, L"Spotlight Invocation Keybind", cv.theme().on_surface,
                                              L"Global desktop shortcut registered by the lightweight tray launcher", 44.0f, 24.0f);

            const FixedWString<96> hk = recording_hotkey_
                ? FixedWString<96>{L"Press shortcut…"}
                : format_hotkey(sh_.settings.hotkey_mods, sh_.settings.hotkey_vk);
            const wchar_t* record_label = recording_hotkey_ ? L"Cancel Recording" : L"Record Keybind";
            Flow keys{8.0f, 8.0f};
            keys.add(240.0f, 40.0f, [&](D2D1_RECT_F kr) {
                const float krad = std::min(cv.theme().button_radius, height(kr) * 0.5f);
                if (is_liquid_glass(cv.theme())) {
                    const bool dark = cv.theme().dark_mode;
                    draw_glass_box(cv, kr, krad,
                                   with_alpha(cv.theme().surface_lowest, dark ? 0.28f : 0.42f),
                                   recording_hotkey_ ? cv.theme().amber : with_alpha(hex(0xffffff), dark ? 0.22f : 0.60f),
                                   recording_hotkey_ ? 1.5f : 1.0f);
                } else {
                    cv.fill_round(kr, krad, cv.theme().surface_lowest);
                    cv.stroke_round(kr, krad, recording_hotkey_ ? cv.theme().amber : cv.theme().outline_variant, recording_hotkey_ ? 1.5f : 1.0f);
                }
                cv.text(hk, kr, Font::BodySemi, recording_hotkey_ ? cv.theme().amber : cv.theme().primary, Align::Center);
            });
            keys.add(button_width(cv, record_label, true, 160.0f), 40.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, glyph::keyboard, record_label, IdRecordHotkey, 0, recording_hotkey_ ? 1 : 0);
            });
            keys.add(button_width(cv, L"Reset (Alt+Space)", false, 118.0f), 40.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, 0, L"Reset (Alt+Space)", IdResetHotkey, 0, 3);
            });

            Flow startup{12.0f, 0.0f};
            flow_text(cv, startup, L"Open on PC startup", Font::Body, cv.theme().on_surface, rw, 32.0f);
            startup.add(44.0f, 32.0f, [&](D2D1_RECT_F r) {
                draw_switch(cv, r.right, (r.top + r.bottom) * 0.5f, startup_enabled_, IdToggleStartup);
            });
            Flow hide_on_blur{12.0f, 0.0f};
            flow_text(cv, hide_on_blur, L"Hide pill when clicking outside", Font::Body, cv.theme().on_surface, rw, 32.0f);
            hide_on_blur.add(44.0f, 32.0f, [&](D2D1_RECT_F r) {
                draw_switch(cv, r.right, (r.top + r.bottom) * 0.5f, sh_.settings.hide_on_focus_loss, IdToggleHideFocus);
            });

            FixedWString<48> idle_lbl;
            if (sh_.settings.ui_idle_timeout_s < 0) {
                idle_lbl.assign(L"UI process timeout: Never");
            } else if (sh_.settings.ui_idle_timeout_s == 0) {
                idle_lbl.assign(L"UI process timeout: 0s (Immediate)");
            } else {
                idle_lbl.assign(L"UI process timeout: ");
                idle_lbl.append(to_fixed_wstr(sh_.settings.ui_idle_timeout_s));
                idle_lbl.push_back(L's');
            }
            Flow options{24.0f, 10.0f};
            options.add_group(startup, rw);
            options.add_group(hide_on_blur, rw);
            options.add(0.0f, 32.0f, [](D2D1_RECT_F) {}, true);
            options.add(button_width(cv, idle_lbl, true, 238.0f), 32.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, glyph::clock, idle_lbl, IdIdleStep);
            });

            const bool contain = parse_thumb_fit(sh_.settings.thumb_fit) == ThumbFit::Contain;
            Flow thumbs{8.0f, 8.0f};
            flow_text(cv, thumbs, L"Image thumbnails:", Font::SmallSemi, cv.theme().on_surface_variant, rw, 32.0f);
            thumbs.add(button_width(cv, L"Fill tile (crop)", false, 120.0f), 32.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, 0, L"Fill tile (crop)", IdThumbFit, static_cast<int>(ThumbFit::Crop), !contain ? 1 : 0);
            });
            thumbs.add(button_width(cv, L"Whole image (fit)", false, 150.0f), 32.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, 0, L"Whole image (fit)", IdThumbFit, static_cast<int>(ThumbFit::Contain), contain ? 1 : 0);
            });

            const bool dbl_preview = parse_thumb_dblclick(sh_.settings.thumb_dblclick) == ThumbDblClick::Preview;
            Flow dblclick{8.0f, 8.0f};
            flow_text(cv, dblclick, L"Double-click thumbnail:", Font::SmallSemi, cv.theme().on_surface_variant, rw, 32.0f);
            dblclick.add(button_width(cv, L"Open in default app", true, 160.0f), 32.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, glyph::open, L"Open in default app", IdThumbDblClick, static_cast<int>(ThumbDblClick::Open), !dbl_preview ? 1 : 0);
            });
            dblclick.add(button_width(cv, L"Open preview", true, 136.0f), 32.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, glyph::zoom, L"Open preview", IdThumbDblClick, static_cast<int>(ThumbDblClick::Preview), dbl_preview ? 1 : 0);
            });

            const bool wheel_zoom = sh_.settings.preview_wheel_zoom;
            Flow preview_wheel{8.0f, 8.0f};
            flow_text(cv, preview_wheel, L"Preview scroll wheel:", Font::SmallSemi, cv.theme().on_surface_variant, rw, 32.0f);
            preview_wheel.add(button_width(cv, L"Switch previews (Ctrl zooms)", false, 200.0f), 32.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, 0, L"Switch previews (Ctrl zooms)", IdPreviewWheelZoom, 0, !wheel_zoom ? 1 : 0);
            });
            preview_wheel.add(button_width(cv, L"Zoom image (Ctrl switches)", false, 190.0f), 32.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, 0, L"Zoom image (Ctrl switches)", IdPreviewWheelZoom, 1, wheel_zoom ? 1 : 0);
            });

            const double dup_thresh = std::clamp(sh_.settings.duplicate_threshold, DUP_MIN, DUP_MAX);
            const bool dup_off = dup_thresh >= 0.999;
            std::array<wchar_t, 24> dup_val_buf; // NOLINT(cppcoreguidelines-pro-type-member-init)
            const int dup_val_len = dup_off
                ? swprintf_s(dup_val_buf.data(), dup_val_buf.size(), L"Off (1.00)")
                : swprintf_s(dup_val_buf.data(), dup_val_buf.size(), L"%.2f", dup_thresh);
            const std::wstring_view dup_val{dup_val_buf.data(), dup_val_len > 0 ? static_cast<size_t>(dup_val_len) : 0u};
            const std::wstring_view dup_desc = L"Group near-identical images in semantic search results (set to 1.00 to disable)";
            const float dup_desc_h = cv.measure_height(dup_desc, Font::Caption, rw);
            const float dup_block_h = 20.0f + 4.0f + dup_desc_h + 6.0f + 24.0f;

            // The launcher could not register the shortcut: say so here instead of leaving a dead key
            const bool hotkey_warn = sh_.hotkey_unavailable() && !recording_hotkey_;
            const std::wstring hotkey_msg = ulp::str::concat_strings(
                format_hotkey(sh_.settings.hotkey_mods, sh_.settings.hotkey_vk),
                L" is already registered by another app, so it cannot open search. Record a different shortcut or close the app that uses it.");
            const float hotkey_msg_h = hotkey_warn ? error_row_height(cv, hotkey_msg, rw) : 0.0f;

            const float keys_y = y + 16.0f + hd.h + 10.0f;
            const float hotkey_msg_y = keys_y + keys.height(rw) + 8.0f;
            const float options_line_y = keys_y + keys.height(rw) + (hotkey_warn ? 8.0f + hotkey_msg_h : 0.0f) + 14.0f;
            const float options_y = options_line_y + 10.0f;
            const float thumbs_y = options_y + options.height(rw) + 16.0f;
            const float dblclick_y = thumbs_y + thumbs.height(rw) + 10.0f;
            const float preview_wheel_y = dblclick_y + dblclick.height(rw) + 10.0f;
            const float dup_y = preview_wheel_y + preview_wheel.height(rw) + 14.0f;
            const float h = dup_y + dup_block_h + 16.0f - y;
            const float next_y = card_begin(cv, x, y, w, h);

            const D2D1_RECT_F side = draw_header(cv, lx, y, rw, hd);
            draw_switch(cv, side.right, side.top + 12.0f, sh_.settings.hotkey_enabled, IdToggleHotkey);
            keys.draw(lx, keys_y, rw);
            if (hotkey_warn) draw_error_row(cv, hotkey_msg, lx, hotkey_msg_y, rw, hotkey_msg_h);
            cv.hline(lx, lx + rw, options_line_y, with_alpha(cv.theme().outline_variant, 0.5f));
            options.draw(lx, options_y, rw);
            thumbs.draw(lx, thumbs_y, rw);
            dblclick.draw(lx, dblclick_y, rw);
            preview_wheel.draw(lx, preview_wheel_y, rw);

            cv.text(L"Duplicate grouping threshold:", rect(lx, dup_y, rw - 96.0f, 20.0f), Font::SmallSemi, cv.theme().on_surface_variant);
            cv.text(dup_val, rect(lx + rw - 96.0f, dup_y, 96.0f, 20.0f), Font::MonoSmall,
                    dup_off ? cv.theme().on_surface_variant : cv.theme().primary, Align::Right);
            cv.text_wrap(dup_desc, rect(lx, dup_y + 22.0f, rw, dup_desc_h + 2.0f), Font::Caption, cv.theme().on_surface_variant);
            const D2D1_RECT_F dup_sr = rect(lx, dup_y + 24.0f + dup_desc_h + 4.0f, rw, 24.0f);
            dup_slider_rect_ = dup_sr;
            const float dup_ratio = static_cast<float>((dup_thresh - DUP_MIN) / (DUP_MAX - DUP_MIN));
            ui::draw_slider(cv, target_, sh_.gfx, glass_, hover_alpha(IdDupThresholdSlider), dup_sr, dup_ratio, dragging_dup_slider_, IdDupThresholdSlider);
            y = next_y;
        }

        // 2. Embeddings AI Model & GPU Batching card
        {
            const float lx = x + 22.0f;
            const float rw = w - 44.0f;

            const CardHeader hd = make_header(cv, rw, L"Embeddings AI Model & Compute", cv.theme().on_surface,
                                              L"Vision weights (.safetensors) and text ONNX / tokenizer directory");

            // Model dir row
            const std::wstring model_dir = to_wide(sh_.settings.model_dir);
            const bool dir_beside = rw - 116.0f >= 220.0f;
            const float dir_w = dir_beside ? rw - 116.0f : rw;
            const float dir_h = mono_row_height(cv, model_dir, dir_w - 20.0f, 32.0f);
            Flow dir_row{8.0f, 8.0f};
            dir_row.add(dir_w, dir_h, [&](D2D1_RECT_F dr) {
                draw_well(cv, dr, 8.0f);
                text_middle(cv, model_dir, inset(dr, 10.0f, 0.0f), Font::MonoSmall, cv.theme().on_surface_variant);
            });
            dir_row.add(button_width(cv, L"Browse…", true, 108.0f), 32.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, glyph::folder, L"Browse…", IdBrowseModelDir);
            });

            // Model name chips + custom field
            Flow chips{8.0f, 8.0f};
            flow_text(cv, chips, L"Model:", Font::SmallSemi, cv.theme().on_surface_variant, rw, 32.0f);
            for (size_t i = 0; i < models_.size() && i < 4; ++i) {
                std::wstring wm = to_wide(models_[i]);
                const bool on = models_[i] == sh_.settings.model_name;
                const float bw = button_width(cv, wm, false, 0.0f);
                chips.add(bw, 32.0f, [&, wm = std::move(wm), i, on](D2D1_RECT_F r) {
                    draw_button(cv, r, 0, wm, IdModelChip, static_cast<int>(i), on ? 1 : 0);
                });
            }
            chips.add(140.0f, 32.0f, [&](D2D1_RECT_F mfr) {
                draw_well(cv, mfr, 8.0f, true, active_field_ == &model_field_);
                model_field_.draw(cv, inset(mfr, 10.0f, 2.0f), Font::Mono, cv.theme().on_surface, cv.theme().outline);
                cv.hit(mfr, IdModelField);
            }, true);

            // What is on disk for the selected model, and a way to fetch what is missing
            const ModelFiles& mf = model_files_;
            const JobView fetch_view = view(model_job_);
            const auto badge = [&cv](Flow& flow, std::wstring_view text, D2D1_COLOR_F col) {
                const float bw = cv.measure(text, Font::Caption) + 28.0f;
                flow.add(bw, 22.0f, [&cv, txt = FixedWString<48>{text}, col, bw](D2D1_RECT_F br) {
                    cv.fill_round(br, 11.0f, with_alpha(col, 0.15f));
                    cv.fill_circle({.x = br.left + 11.0f, .y = br.top + 11.0f}, 3.5f, col);
                    cv.text(txt, rect(br.left + 20.0f, br.top, bw - 22.0f, 22.0f), Font::Caption, col);
                });
            };
            Flow files{8.0f, 6.0f};
            FixedWString<48> weights_lbl{L"Weights missing"};
            if (mf.weights) {
                weights_lbl.assign(L"Weights  ");
                weights_lbl.append(format_size(mf.weights_bytes));
            }
            badge(files, weights_lbl, mf.weights ? cv.theme().mint : cv.theme().error);
            badge(files, mf.tokenizer ? L"Tokenizer" : L"Tokenizer missing", mf.tokenizer ? cv.theme().mint : cv.theme().error);
            badge(files,
                  mf.ort ? L"Text ORT" : (mf.onnx ? L"Text ONNX (will optimize)" : L"Text model not exported yet"),
                  mf.ort ? cv.theme().mint : cv.theme().amber);
            const auto enc_state = sh_.engine.encoder().state();
            if (enc_state == TextEncoder::State::Ready) {
                badge(files, L"Search model loaded", cv.theme().mint);
            } else if (enc_state == TextEncoder::State::Exporting) {
                badge(files, L"Optimizing text model…", cv.theme().primary);
            } else if (enc_state == TextEncoder::State::Loading) {
                badge(files, L"Loading search model…", cv.theme().primary);
            }
            const std::wstring enc_error = enc_state == TextEncoder::State::Failed ? sh_.engine.encoder().error() : std::wstring{};
            const float enc_error_h = enc_error.empty() ? 0.0f : error_row_height(cv, enc_error, rw);

            const bool show_fetch = !mf.weights || !mf.tokenizer || (model_job_.busy && model_job_target_ == sh_.settings.model_name);
            repo_field_.placeholder = to_wide(default_repo());
            FixedWString<32> fetch_label{L"Download Model"};
            if (model_job_.busy) {
                if (fetch_view.total > 0) {
                    fetch_label.assign(L"Cancel  •  ");
                    fetch_label.append(to_fixed_wstr(fetch_view.done * 100 / fetch_view.total));
                    fetch_label.push_back(L'%');
                } else {
                    fetch_label.assign(L"Cancel");
                }
            }
            Flow fetch{8.0f, 8.0f};
            flow_text(cv, fetch, L"Hugging Face repo:", Font::SmallSemi, cv.theme().on_surface_variant, rw, 32.0f);
            fetch.add(200.0f, 32.0f, [&](D2D1_RECT_F fr) {
                draw_well(cv, fr, 8.0f, true, active_field_ == &repo_field_);
                repo_field_.draw(cv, inset(fr, 10.0f, 2.0f), Font::Mono, cv.theme().on_surface, cv.theme().outline);
                cv.hit(fr, IdRepoField);
            }, true);
            fetch.add(button_width(cv, fetch_label, true, 170.0f), 32.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, model_job_.busy ? glyph::close : glyph::download, fetch_label, IdDownloadModel, 0, model_job_.busy ? 2 : 1);
            });
            std::wstring fetch_note = fetch_view.log;
            if (model_job_.busy && fetch_view.total > 0) {
                append_to(fetch_note, L"  ", format_size(fetch_view.done), L" / ", format_size(fetch_view.total));
            }
            const float fetch_note_h = fetch_note.empty() ? 0.0f : text_height(cv, fetch_note, Font::Caption, rw, 18.0f);
            const std::string custom_repo = to_utf8(trim(repo_field_.text));
            const std::string typed_model = to_utf8(trim(model_field_.text));
            const std::string& effective_model = typed_model.empty() ? sh_.settings.model_name : typed_model;
            const BuiltinModel* builtin = find_builtin_model(effective_model);
            const bool model_warn = builtin == nullptr ||
                (!custom_repo.empty() && custom_repo != builtin->repo);
            const std::wstring_view model_warn_text =
                L"Only PE-Core-L-14-336 and Mistral-Multimodal-Embed-1B are fully tested. Other open_clip models or Hugging Face repos may have incompatible file layouts, tokenizers, or ONNX export issues.";
            const float model_warn_h = model_warn ? error_row_height(cv, model_warn_text, rw) : 0.0f;

            // Device & VRAM Batch size
            const bool is_cpu = sh_.settings.device == "cpu";
            Flow device{6.0f, 0.0f};
            flow_text(cv, device, L"Device:", Font::SmallSemi, cv.theme().on_surface_variant, rw, 32.0f);
            device.add(button_width(cv, L"GPU (ROCm / CUDA)", true, 138.0f), 32.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, glyph::chip, L"GPU (ROCm / CUDA)", IdDeviceAuto, 0, !is_cpu ? 1 : 0);
            });
            device.add(button_width(cv, L"CPU Only", false, 86.0f), 32.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, 0, L"CPU Only", IdDeviceCpu, 0, is_cpu ? 1 : 0);
            });

            Flow batch{5.0f, 8.0f};
            flow_text(cv, batch, L"Batch size:", Font::SmallSemi, cv.theme().on_surface_variant, rw, 32.0f);
            static constexpr std::array<uint32_t, 5> batches = {0, 32, 64, 128, 256};
            for (const uint32_t b : batches) {
                const FixedWString<16> bl = b == 0 ? FixedWString<16>{L"Auto (VRAM)"} : to_fixed_wstr<16>(b);
                batch.add(button_width(cv, bl, false, b == 0 ? 92.0f : 44.0f), 32.0f, [&, b, bl](D2D1_RECT_F r) {
                    draw_button(cv, r, 0, bl, IdBatchPreset, static_cast<int>(b), sh_.settings.batch_size == b ? 1 : 0);
                });
            }
            const bool custom_batch = sh_.settings.batch_size > 0 &&
                sh_.settings.batch_size != 32 && sh_.settings.batch_size != 64 &&
                sh_.settings.batch_size != 128 && sh_.settings.batch_size != 256;
            batch.add(64.0f, 32.0f, [&](D2D1_RECT_F bfr) {
                draw_well(cv, bfr, 8.0f, true, active_field_ == &batch_field_ || custom_batch);
                batch_field_.draw(cv, inset(bfr, 8.0f, 2.0f), Font::Mono, cv.theme().on_surface, cv.theme().outline);
                cv.hit(bfr, IdBatchField);
            }, true);

            Flow compute{14.0f, 8.0f};
            compute.add_group(device, rw);
            compute.add_group(batch, rw, true);

            const bool batch_warn = sh_.settings.batch_size >= 128;
            const bool auto_batch_matches_model = sh_.index_state.auto_batch > 0 &&
                sh_.index_state.auto_batch_key.starts_with(ulp::str::concat_strings(sh_.settings.model_name, "|"));
            std::wstring batch_note;
            if (batch_warn) {
                batch_note = L"High fixed batch sizes may exceed VRAM and trigger driver resets; OOM automatically halves the batch.";
            } else if (sh_.settings.batch_size == 0) {
                batch_note = auto_batch_matches_model
                    ? ulp::str::concat_strings(L"Auto chose ", to_fixed_wstr(sh_.index_state.auto_batch), L" on the last run. Backs off automatically on out-of-memory.")
                    : L"Auto measures the fastest batch size on first index. Backs off automatically on out-of-memory.";
            } else {
                batch_note = L"Auto probes free VRAM on startup and backs off automatically on out-of-memory.";
            }
            // The measured size is kept until the model or GPU changes; this forgets it so the next run measures again
            const bool can_reset_batch = sh_.settings.batch_size == 0 && auto_batch_matches_model;
            const float note_x = batch_warn ? 22.0f : 0.0f;
            Flow note{10.0f, 4.0f};
            flow_text(cv, note, batch_note, Font::Caption, batch_warn ? cv.theme().amber : cv.theme().outline, rw - note_x, 24.0f, true);
            if (can_reset_batch) {
                note.add(button_width(cv, L"Reset learnt size", false, 0.0f), 24.0f, [&](D2D1_RECT_F r) {
                    draw_button(cv, r, 0, L"Reset learnt size", IdResetAutoBatch);
                });
            }
            const float note_h = note.height(rw - note_x);

            // Custom vision script override
            const std::wstring scr = sh_.settings.vision_script.empty() ? L"Bundled (python\\usyseek_vision.py)" : to_wide(sh_.settings.vision_script);
            const float script_label_w = cv.measure(L"Vision script:", Font::SmallSemi) + 4.0f;
            const float custom_w = button_width(cv, L"Custom…", true, 96.0f);
            const float reset_w = button_width(cv, L"Reset", false, 58.0f);
            const float beside_box_w = rw - script_label_w - custom_w - reset_w - 24.0f;
            const bool script_beside = beside_box_w >= 200.0f;
            const float script_box_w = script_beside ? beside_box_w : rw;
            const float script_box_h = mono_row_height(cv, scr, script_box_w - 20.0f, 30.0f);
            Flow script{8.0f, 8.0f};
            flow_text(cv, script, L"Vision script:", Font::SmallSemi, cv.theme().on_surface_variant, rw, 30.0f);
            script.add(script_box_w, script_box_h, [&](D2D1_RECT_F sr) {
                draw_well(cv, sr, 8.0f);
                text_middle(cv, scr, inset(sr, 10.0f, 0.0f), Font::MonoSmall, cv.theme().on_surface_variant);
            });
            script.add(custom_w, 30.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, glyph::code, L"Custom…", IdBrowseScript);
            });
            script.add(reset_w, 30.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, 0, L"Reset", IdClearScript, 0, 3);
            });

            const float dir_y = y + 16.0f + hd.h + 10.0f;
            const float chips_y = dir_y + dir_row.height(rw) + 10.0f;
            const float files_y = chips_y + chips.height(rw) + 10.0f;
            const float enc_error_y = files_y + files.height(rw) + 6.0f;
            const float fetch_y = enc_error_y + (enc_error.empty() ? 0.0f : enc_error_h + 6.0f) + 2.0f;
            const float fetch_note_y = fetch_y + (show_fetch ? fetch.height(rw) + 6.0f : 0.0f);
            const float model_warn_y = fetch_note_y + (fetch_note.empty() ? 0.0f : fetch_note_h + 6.0f);
            const float compute_y = model_warn_y + (model_warn ? model_warn_h + 6.0f : 0.0f) + 6.0f;
            const float note_y = compute_y + compute.height(rw) + 6.0f;
            const float script_y = note_y + note_h + 8.0f;
            const float h = script_y + script.height(rw) + 16.0f - y;
            const float next_y = card_begin(cv, x, y, w, h);

            draw_header(cv, lx, y, rw, hd);
            dir_row.draw(lx, dir_y, rw);
            chips.draw(lx, chips_y, rw);
            files.draw(lx, files_y, rw);
            if (!enc_error.empty()) draw_error_row(cv, enc_error, lx, enc_error_y, rw, enc_error_h);
            if (show_fetch) fetch.draw(lx, fetch_y, rw);
            if (!fetch_note.empty()) {
                cv.text_wrap(fetch_note, rect(lx, fetch_note_y, rw, fetch_note_h), Font::Caption, fetch_view.failed ? cv.theme().error : cv.theme().outline);
            }
            if (model_warn) {
                cv.icon(glyph::warning, rect(lx, model_warn_y, 18.0f, 20.0f), cv.theme().amber, Font::IconSmall);
                cv.text_wrap(model_warn_text, rect(lx + 22.0f, model_warn_y, rw - 22.0f, model_warn_h), Font::Caption, cv.theme().amber);
            }
            compute.draw(lx, compute_y, rw);
            if (batch_warn) {
                cv.icon(glyph::warning, rect(lx, note_y + 2.0f, 18.0f, 20.0f), cv.theme().amber, Font::IconSmall);
            }
            note.draw(lx + note_x, note_y, rw - note_x);
            script.draw(lx, script_y, rw);
            y = next_y;
        }

        // 2a. Supported Models Card (quick download / switch for officially tested models)
        {
            const float lx = x + 22.0f;
            const float rw = w - 44.0f;
            const CardHeader hd = make_header(
                cv, rw, L"Supported Models", cv.theme().on_surface,
                L"Officially supported embedding models — download or switch with one click");

            const JobView job_v = view(model_job_);
            const float use_w = button_width(cv, L"Use", false, 58.0f);
            const float active_badge_w = cv.measure(L"Active", Font::Caption) + 18.0f;
            const float dl_badge_w = cv.measure(L"Downloaded", Font::Caption) + 18.0f;

            struct BuiltinRowState {
                std::wstring title;
                std::wstring subtitle;
                FixedWString<32> dl_label;
                bool active = false;
                bool downloaded = false;
                bool downloading_this = false;
                bool download_disabled = false;
                bool can_use = false;
                float dl_w = 0.0f;
                float y = 0.0f;
                float h = 0.0f;
                float title_w = 0.0f;
                float title_h = 0.0f;
                float sub_h = 0.0f;
                float text_w = 0.0f;
                float actions_w = 0.0f;
                float badge_w = 0.0f;
                bool beside = true;
                bool badge_inline = true;
            };
            std::array<BuiltinRowState, BUILTIN_MODELS.size()> brows{};
            float cy = y + 16.0f + hd.h + 10.0f;
            for (size_t i = 0; i < BUILTIN_MODELS.size(); ++i) {
                const BuiltinModel& b = BUILTIN_MODELS[i];
                auto& row = brows[i];
                row.title = to_wide(b.name);
                row.subtitle = std::wstring{b.summary};
                row.active = (sh_.settings.model_name == b.name);
                const auto dm_it = std::ranges::find_if(downloaded_models_, [&](const ModelStorageInfo& m) { return m.name == b.name; });
                const bool has_weights = dm_it != downloaded_models_.end() && dm_it->weights;
                const bool allow_shared_tok = b.name != "Mistral-Multimodal-Embed-1B";
                const bool has_tok = (dm_it != downloaded_models_.end() && dm_it->tokenizer) ||
                                     (allow_shared_tok && has_shared_tokenizer_);
                row.downloaded = has_weights && has_tok;
                row.downloading_this = model_job_.busy && model_job_target_ == b.name;
                row.download_disabled = model_job_.busy && !row.downloading_this;
                row.can_use = !row.active && row.downloaded && !row.downloading_this;

                const bool show_dl = !row.downloaded || row.downloading_this;
                if (row.downloading_this) {
                    if (job_v.total > 0) {
                        row.dl_label.assign(L"Cancel  •  ");
                        row.dl_label.append(to_fixed_wstr(job_v.done * 100 / job_v.total));
                        row.dl_label.push_back(L'%');
                    } else {
                        row.dl_label.assign(L"Cancel");
                    }
                } else {
                    row.dl_label.assign(L"Download");
                }
                row.dl_w = show_dl ? button_width(cv, row.dl_label, true, 108.0f) : 0.0f;
                row.actions_w = (row.can_use ? use_w : 0.0f) + (row.can_use && show_dl ? 8.0f : 0.0f) + row.dl_w;
                row.beside = row.actions_w == 0.0f || (rw - 24.0f - row.actions_w - 12.0f) >= 210.0f;
                row.text_w = (row.beside && row.actions_w > 0.0f) ? (rw - 24.0f - row.actions_w - 12.0f) : (rw - 24.0f);
                row.badge_w = row.active ? active_badge_w : (row.downloaded ? dl_badge_w : 0.0f);
                const float title_nat_w = cv.measure(row.title, Font::BodySemi) + 2.0f;
                row.badge_inline = row.badge_w > 0.0f && (title_nat_w + 8.0f + row.badge_w <= row.text_w);
                row.title_w = row.badge_inline ? title_nat_w : row.text_w;
                row.title_h = text_height(cv, row.title, Font::BodySemi, row.title_w, 20.0f);
                row.sub_h = text_height(cv, row.subtitle, Font::Caption, row.text_w, 16.0f);
                const float badge_extra = (row.badge_w > 0.0f && !row.badge_inline) ? 24.0f : 0.0f;
                const float text_h = row.title_h + badge_extra + 2.0f + row.sub_h;
                row.y = cy;
                row.h = (row.beside || row.actions_w == 0.0f) ? std::max(52.0f, 16.0f + text_h) : (16.0f + text_h + 8.0f + 30.0f);
                cy += row.h + 6.0f;
            }

            std::wstring builtin_log;
            if (!job_v.log.empty() && find_builtin_model(model_job_target_) != nullptr &&
                model_job_target_ != sh_.settings.model_name) {
                builtin_log = job_v.log;
                if (model_job_.busy && job_v.total > 0) {
                    append_to(builtin_log, L"  ", format_size(job_v.done), L" / ", format_size(job_v.total));
                }
            }
            const float builtin_log_y = cy;
            const float builtin_log_h = builtin_log.empty() ? 0.0f : text_height(cv, builtin_log, Font::Caption, rw, 18.0f);
            const float card_h = (builtin_log.empty() ? (cy - 6.0f) : (builtin_log_y + builtin_log_h)) + 16.0f - y;
            const float next_y = card_begin(cv, x, y, w, card_h);

            draw_header(cv, lx, y, rw, hd);
            for (size_t i = 0; i < brows.size(); ++i) {
                const auto& row = brows[i];
                const D2D1_RECT_F ir = rect(lx, row.y, rw, row.h);
                draw_well(cv, ir, 10.0f, row.active, row.active);

                const float tx = ir.left + 12.0f;
                const float ty = ir.top + 8.0f;
                cv.text_wrap(row.title, rect(tx, ty, row.title_w, row.title_h), Font::BodySemi, cv.theme().on_surface);
                float sub_y = ty + row.title_h + 2.0f;
                if (row.badge_w > 0.0f) {
                    const D2D1_RECT_F br = row.badge_inline
                        ? rect(tx + row.title_w + 8.0f, ty + std::max(0.0f, (row.title_h - 18.0f) * 0.5f), row.badge_w, 18.0f)
                        : rect(tx, ty + row.title_h + 3.0f, row.badge_w, 18.0f);
                    if (!row.badge_inline) sub_y += 24.0f;
                    const D2D1_COLOR_F bcol = row.active ? cv.theme().mint : cv.theme().primary;
                    cv.fill_round(br, 9.0f, with_alpha(bcol, 0.16f));
                    cv.text(row.active ? L"Active" : L"Downloaded", br, Font::Caption, bcol, Align::Center);
                }
                cv.text_wrap(row.subtitle, rect(tx, sub_y, row.text_w, row.sub_h), Font::Caption, cv.theme().on_surface_variant);

                if (row.actions_w > 0.0f) {
                    float bx = row.beside ? (ir.right - 12.0f - row.actions_w) : tx;
                    const float by = row.beside ? (ir.top + ((row.h - 30.0f) * 0.5f)) : (ir.bottom - 38.0f);
                    const int idx = static_cast<int>(i);
                    if (row.can_use) {
                        draw_button(cv, rect(bx, by, use_w, 30.0f), 0, L"Use", IdUseBuiltinModel, idx, 0);
                        bx += use_w + 8.0f;
                    }
                    if (row.dl_w > 0.0f) {
                        if (row.download_disabled) {
                            draw_disabled_button(cv, rect(bx, by, row.dl_w, 30.0f), glyph::download, row.dl_label, IdDownloadBuiltinDisabled, idx);
                        } else {
                            draw_button(cv, rect(bx, by, row.dl_w, 30.0f),
                                        row.downloading_this ? glyph::close : glyph::download,
                                        row.dl_label, IdDownloadBuiltinModel, idx, row.downloading_this ? 2 : 1);
                        }
                    }
                }
            }
            if (!builtin_log.empty()) {
                cv.text_wrap(builtin_log, rect(lx, builtin_log_y, rw, builtin_log_h), Font::Caption,
                             job_v.failed ? cv.theme().error : cv.theme().outline);
            }
            y = next_y;
        }

        // 2b. Downloaded Models Card
        {
            std::vector<StorageRow> rows;
            rows.reserve(downloaded_models_.size());
            for (const ModelStorageInfo& m : downloaded_models_) {
                const bool is_active = m.name == sh_.settings.model_name;
                std::wstring sub;
                const auto add_part = [&](std::wstring_view part) {
                    if (!sub.empty()) sub += L"  •  ";
                    sub += part;
                };
                if (m.weights) add_part(L"Weights");
                if (m.tokenizer) add_part(L"Tokenizer");
                if (m.ort) {
                    add_part(L"Text ORT");
                } else if (m.onnx) {
                    add_part(L"Text ONNX");
                }
                if (m.partial) add_part(L"Partial download");
                if (!m.weights) add_part(L"Missing weights");
                add_part(format_size(m.bytes));
                rows.push_back({
                    .title = to_wide(m.name),
                    .subtitle = std::move(sub),
                    .active = is_active,
                    .can_use = !is_active && m.weights,
                    .delete_disabled = is_active && sh_.indexer_running,
                });
            }
            y = draw_storage_list_card(
                cv, x, y, w, L"Downloaded Models",
                L"Model files found in the configured model folder — switch or delete unused models",
                L"No downloaded model files found in this folder.", rows,
                IdRefreshModels, IdUseDownloadedModel, IdDeleteModel, IdDeleteModelDisabled);
        }

        // 3. Python Environment Card (.venv or portable NuGet Python)
        {
            const JobView venv_view = view(venv_job_);
            const std::wstring& venv_log = venv_view.log;
            const bool venv_busy = venv_job_.busy;
            const bool has_log = !venv_log.empty();
            const float lx = x + 22.0f;
            const float rw = w - 44.0f;

            std::error_code ec;
            const bool ver_ok = venv_.exists && fs::exists(venv_.python_exe, ec);
            const std::wstring ready_txt = venv_.portable ? L"Portable Ready" : L".venv Ready";
            const std::wstring st_txt = venv_busy ? L"Running task…" : (ver_ok ? ready_txt : (venv_.exists ? L"Missing python.exe" : L"Not found"));
            const D2D1_COLOR_F st_col = venv_busy ? cv.theme().amber : (ver_ok ? cv.theme().mint : cv.theme().error);
            const float sw = cv.measure(st_txt, Font::Caption) + 26.0f;

            const CardHeader hd = make_header(cv, rw, L"Python Environment", cv.theme().on_surface,
                                              L"Any Python 3.10+ .venv or portable Python folder with PyTorch & open-clip (runs out-of-process)", sw, 24.0f);

            // Details box
            const std::wstring env_path = to_wide(sh_.settings.venv_dir);
            const std::wstring py_info = venv_.exists
                ? ulp::str::concat_strings(L"Python ", venv_.version, venv_.portable ? L"  (portable: " : L"  (venv of ", venv_.home, L")")
                : std::wstring{L"No pyvenv.cfg or python.exe in selected folder"};
            const std::wstring pkgs = venv_pkgs_.empty() ? L"—" : venv_pkgs_;
            const float value_w = rw - 120.0f;
            const bool select_beside = value_w - 92.0f >= 150.0f;
            const float env_w = select_beside ? value_w - 92.0f : value_w;
            const float env_text_h = text_height(cv, env_path, Font::MonoSmall, env_w, 22.0f);
            const float env_h = select_beside ? std::max(24.0f, env_text_h) : env_text_h + 4.0f + 24.0f;
            const float py_h = text_height(cv, py_info, Font::Small, value_w, 22.0f);
            const float pkgs_h = text_height(cv, pkgs, Font::Caption, value_w, 22.0f);
            const float box_h = 8.0f + env_h + 2.0f + py_h + 2.0f + pkgs_h + 6.0f;

            // Portable Python (NuGet) row
            static constexpr std::array<const char*, 4> versions = {"3.14", "3.13", "3.12", "3.11"};
            FixedWString<32> dl_label{L"Download & Use"};
            if (venv_view.total > 0 && venv_busy) {
                dl_label.assign(L"Downloading ");
                dl_label.append(to_fixed_wstr(venv_view.done * 100 / venv_view.total));
                dl_label.push_back(L'%');
            }
            Flow portable{8.0f, 8.0f};
            flow_text(cv, portable, L"Portable Python:", Font::SmallSemi, cv.theme().on_surface_variant, rw, 30.0f);
            for (size_t i = 0; i < versions.size(); ++i) {
                const bool on = sh_.settings.python_version == versions[i];
                portable.add(52.0f, 30.0f, [&, i, on](D2D1_RECT_F r) {
                    draw_button(cv, r, 0, to_wide(versions[i]), IdPyVerChip, static_cast<int>(i), on ? 1 : 0);
                });
            }
            portable.add(78.0f, 30.0f, [&](D2D1_RECT_F pvr) {
                draw_well(cv, pvr, 8.0f, true, active_field_ == &py_ver_field_);
                py_ver_field_.draw(cv, inset(pvr, 8.0f, 2.0f), Font::Mono, cv.theme().on_surface, cv.theme().outline);
                cv.hit(pvr, IdPyVerField);
            });
            portable.add(0.0f, 30.0f, [](D2D1_RECT_F) {}, true);
            portable.add(button_width(cv, dl_label, true, 196.0f), 30.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, glyph::download, dl_label, IdDownloadNugetPy, 0, 1);
            });

            // Torch installer backend row
            static constexpr std::array<const char*, 4> backends = {"rocm", "cuda", "cpu", "manual"};
            static constexpr std::array<const wchar_t*, 4> blabels = {L"AMD ROCm", L"NVIDIA CUDA", L"CPU", L"Manual"};
            Flow backend{8.0f, 8.0f};
            flow_text(cv, backend, L"PyTorch stack:", Font::SmallSemi, cv.theme().on_surface_variant, rw, 30.0f);
            for (size_t i = 0; i < backends.size(); ++i) {
                const bool on = sh_.settings.torch_backend == backends[i];
                const wchar_t* blabel = blabels[i];
                backend.add(button_width(cv, blabel, false, i == 3 ? 78.0f : 98.0f), 30.0f, [&, i, on, blabel](D2D1_RECT_F r) {
                    draw_button(cv, r, 0, blabel, IdBackendChip, static_cast<int>(i), on ? 1 : 0);
                });
            }
            if (sh_.settings.torch_backend == "rocm") {
                Flow arch{4.0f, 0.0f};
                flow_text(cv, arch, L"Arch:", Font::Small, cv.theme().outline, rw, 30.0f);
                arch.add(86.0f, 30.0f, [&](D2D1_RECT_F ar) {
                    draw_well(cv, ar, 8.0f, true, active_field_ == &arch_field_);
                    arch_field_.draw(cv, inset(ar, 8.0f, 2.0f), Font::Mono, cv.theme().on_surface, cv.theme().outline);
                    cv.hit(ar, IdArchField);
                });
                backend.add_group(arch, rw);
            } else if (sh_.settings.torch_backend == "cuda") {
                Flow cuda{4.0f, 0.0f};
                flow_text(cv, cuda, L"CUDA:", Font::Small, cv.theme().outline, rw, 30.0f);
                for (size_t i = 0; i < cuda_versions.size(); ++i) {
                    std::wstring vl = to_wide(cuda_versions[i]);
                    const bool on = sh_.settings.cuda_version == cuda_versions[i];
                    const float bw = button_width(cv, vl, false, 56.0f);
                    cuda.add(bw, 30.0f, [&, i, vl = std::move(vl), on](D2D1_RECT_F r) {
                        draw_button(cv, r, 0, vl, IdCudaPreset, static_cast<int>(i), on ? 1 : 0);
                    });
                }
                const bool custom_cuda = std::ranges::find(cuda_versions, sh_.settings.cuda_version) == cuda_versions.end();
                cuda.add(72.0f, 30.0f, [&, custom_cuda](D2D1_RECT_F cr) {
                    draw_well(cv, cr, 8.0f, true, active_field_ == &cuda_field_ || custom_cuda);
                    cuda_field_.draw(cv, inset(cr, 8.0f, 2.0f), Font::Mono, cv.theme().on_surface, cv.theme().outline);
                    cv.hit(cr, IdCudaField);
                });
                flow_text(cv, cuda, L"Pick the newest version your NVIDIA driver supports.", Font::Caption, cv.theme().outline, rw, 30.0f);
                backend.add_group(cuda, rw);
            }
            backend.add(0.0f, 30.0f, [](D2D1_RECT_F) {}, true);
            backend.add(button_width(cv, L"Open CMD in .venv", true, 196.0f), 30.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, glyph::terminal, L"Open CMD in .venv", IdOpenTerminal);
            });

            // GPU float precision override row
            static constexpr std::array<const char*, 4> dtypes = {"auto", "float16", "bfloat16", "float32"};
            static constexpr std::array<const wchar_t*, 4> dlabels = {L"Auto", L"Float16", L"BFloat16", L"Float32"};
            Flow precision{8.0f, 8.0f};
            flow_text(cv, precision, L"GPU precision:", Font::SmallSemi, cv.theme().on_surface_variant, rw, 30.0f);
            for (size_t i = 0; i < dtypes.size(); ++i) {
                const bool on = sh_.settings.gpu_dtype == dtypes[i] ||
                    (i == 0 && sh_.settings.gpu_dtype.empty());
                const wchar_t* dlabel = dlabels[i];
                precision.add(button_width(cv, dlabel, false, i == 0 ? 64.0f : 82.0f), 30.0f, [&, i, on, dlabel](D2D1_RECT_F r) {
                    draw_button(cv, r, 0, dlabel, IdGpuDtypeChip, static_cast<int>(i), on ? 1 : 0);
                });
            }
            flow_text(cv, precision,
                      L"Auto uses FP16 for CLIP/PE-Core and BF16 for Mistral. On RDNA2 (RX 6000), Float16 is faster.",
                      Font::Caption, cv.theme().outline, rw, 30.0f);

            // Optional custom Torch pip args row
            Flow torch{8.0f, 8.0f};
            flow_text(cv, torch, L"Torch pip args:", Font::SmallSemi, cv.theme().on_surface_variant, rw, 30.0f);
            torch.add(200.0f, 30.0f, [&](D2D1_RECT_F tfr) {
                draw_well(cv, tfr, 8.0f, true, active_field_ == &torch_field_);
                torch_field_.draw(cv, inset(tfr, 10.0f, 2.0f), Font::MonoSmall, cv.theme().on_surface, cv.theme().outline);
                cv.hit(tfr, IdTorchField);
            }, true);

            // Action buttons
            const float action_w = std::max({button_width(cv, L"Install / Update Packages", true, 0.0f),
                                             button_width(cv, L"Create / Recreate Venv", true, 0.0f),
                                             button_width(cv, L"Delete Venv", true, 0.0f),});
            Flow actions{8.0f, 8.0f};
            actions.add(action_w, 36.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, glyph::download, L"Install / Update Packages", IdUpdateVenv);
            }, true);
            actions.add(action_w, 36.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, glyph::refresh, L"Create / Recreate Venv", IdRecreateVenv);
            }, true);
            actions.add(action_w, 36.0f, [&](D2D1_RECT_F r) {
                draw_button(cv, r, glyph::del, L"Delete Venv", IdDeleteVenv, 0, 2);
            }, true);

            const float log_h = has_log ? mono_row_height(cv, venv_log, rw - 20.0f, 72.0f) : 0.0f;

            const float box_y = y + 16.0f + hd.h + 10.0f;
            const float portable_y = box_y + box_h + 12.0f;
            const float backend_y = portable_y + portable.height(rw) + 8.0f;
            const float precision_y = backend_y + backend.height(rw) + 8.0f;
            const float torch_y = precision_y + precision.height(rw) + 8.0f;
            const float actions_y = torch_y + torch.height(rw) + 12.0f;
            const float log_y = actions_y + actions.height(rw) + 10.0f;
            const float h = (has_log ? log_y + log_h : log_y - 10.0f) + 16.0f - y;
            const float next_y = card_begin(cv, x, y, w, h);

            const D2D1_RECT_F sbr = draw_header(cv, lx, y, rw, hd);
            cv.fill_round(sbr, 12.0f, with_alpha(st_col, 0.16f));
            cv.fill_circle({.x = sbr.left + 11.0f, .y = sbr.top + 12.0f}, 3.5f, st_col);
            cv.text(st_txt, rect(sbr.left + 20.0f, sbr.top, sw - 22.0f, 24.0f), Font::Caption, st_col);

            const D2D1_RECT_F box = rect(lx, box_y, rw, box_h);
            draw_well(cv, box, 10.0f, true);
            float ry = box_y + 8.0f;
            cv.text(L"Env Path:", rect(lx + 14.0f, ry, 96.0f, 22.0f), Font::Caption, cv.theme().outline);
            text_middle(cv, env_path, rect(lx + 110.0f, ry, env_w, env_text_h), Font::MonoSmall, cv.theme().primary);
            const D2D1_RECT_F select_r = select_beside ? rect(lx + rw - 92.0f, ry - 2.0f, 84.0f, 24.0f)
                                                       : rect(lx + 110.0f, ry + env_text_h + 4.0f, 84.0f, 24.0f);
            draw_button(cv, select_r, glyph::folder, L"Select…", IdBrowseVenv);

            ry += env_h + 2.0f;
            cv.text(L"Interpreter:", rect(lx + 14.0f, ry, 96.0f, 22.0f), Font::Caption, cv.theme().outline);
            text_middle(cv, py_info, rect(lx + 110.0f, ry, value_w, py_h), Font::Small, cv.theme().on_surface);

            ry += py_h + 2.0f;
            cv.text(L"Packages:", rect(lx + 14.0f, ry, 96.0f, 22.0f), Font::Caption, cv.theme().outline);
            text_middle(cv, pkgs, rect(lx + 110.0f, ry, value_w, pkgs_h), Font::Caption, cv.theme().on_surface_variant);

            portable.draw(lx, portable_y, rw);
            backend.draw(lx, backend_y, rw);
            precision.draw(lx, precision_y, rw);
            torch.draw(lx, torch_y, rw);
            actions.draw(lx, actions_y, rw);

            if (has_log) {
                const D2D1_RECT_F lr = rect(lx, log_y, rw, log_h);
                if (venv_view.failed) {
                    const float lrad = offset_radius(cv.theme().button_radius, -2.0f);
                    cv.fill_round(lr, lrad, with_alpha(cv.theme().error_container, is_liquid_glass(cv.theme()) ? 0.28f : 0.35f));
                    cv.stroke_round(lr, lrad, with_alpha(cv.theme().error, 0.45f));
                } else {
                    draw_well(cv, lr, 8.0f);
                }
                cv.text_wrap(venv_log, inset(lr, 10.0f, 6.0f), Font::MonoSmall,
                             venv_view.failed ? cv.theme().error : cv.theme().on_surface_variant);
            }
            y = next_y;
        }
        return y;
    }

    // ------------------------------------------------------------------------------------------
    // Dialogs & Venv actions
    // ------------------------------------------------------------------------------------------

    std::optional<fs::path> pick_path(bool folder, const wchar_t* filter_name = nullptr, const wchar_t* filter_spec = nullptr) {
        wil::com_ptr<IFileOpenDialog> dlg;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return std::nullopt;
        DWORD opts = 0;
        dlg->GetOptions(&opts);
        opts |= static_cast<DWORD>(FOS_FORCEFILESYSTEM) | static_cast<DWORD>(FOS_PATHMUSTEXIST) | static_cast<DWORD>(folder ? FOS_PICKFOLDERS : FOS_FILEMUSTEXIST);
        dlg->SetOptions(opts);
        if (!folder && filter_name && filter_spec) {
            const COMDLG_FILTERSPEC spec{.pszName = filter_name, .pszSpec = filter_spec};
            dlg->SetFileTypes(1, &spec);
        }
        if (FAILED(dlg->Show(hwnd_))) return std::nullopt;
        wil::com_ptr<IShellItem> item;
        if (FAILED(dlg->GetResult(&item))) return std::nullopt;
        wil::unique_cotaskmem_string raw;
        if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw))) return std::nullopt;
        return fs::path{raw.get()};
    }

    void open_venv_terminal() {
        const fs::path vdir = to_wide(sh_.settings.venv_dir);
        const fs::path act = vdir / L"Scripts" / L"activate.bat";
        std::wstring args;
        if (fs::exists(act)) {
            args = ulp::str::concat_strings(L"/k \"\"", act.wstring(), L"\"\"");
        } else if (venv_.portable) {
            // Portable Python: put the interpreter and its Scripts folder first on PATH
            args = ulp::str::concat_strings(L"/k \"set \"PATH=", venv_.home, L";", venv_.home, L"\\Scripts;%PATH%\"\"");
        }
        SHELLEXECUTEINFOW sei{.cbSize = sizeof(sei)};
        sei.lpVerb = L"open";
        sei.lpFile = L"cmd.exe";
        sei.lpParameters = args.c_str();
        sei.lpDirectory = vdir.c_str();
        sei.nShow = SW_SHOWNORMAL;
        if (!ShellExecuteExW(&sei)) {
            sh_.notify("error", "Venv", "Failed to open terminal in venv folder", win32_error_utf8(), "venv-cmd");
        }
    }

    // ------------------------------------------------------------------------------------------
    // Background jobs (downloads, package installs)
    // ------------------------------------------------------------------------------------------

    /// One background task and what it reports. Workers write through `report*`, which also asks for a
    /// repaint; the UI thread draws a snapshot. Nothing a worker does ever posts more than one pending message,
    /// so a chatty download cannot bury mouse and keyboard input the way one message per progress tick did.
    struct Job {
        bool busy = false; // UI thread only
        std::mutex m;
        std::wstring log;  // latest line
        bool failed = false;
        uint64_t done = 0, total = 0; // download progress, total 0 = nothing to show
        std::jthread thread;          // last member: joined before the state it writes to goes away
    };
    struct JobView {
        std::wstring log;
        bool failed = false;
        uint64_t done = 0, total = 0;
    };

    static JobView view(Job& job) {
        const std::scoped_lock lk{job.m};
        return {.log = job.log, .failed = job.failed, .done = job.done, .total = job.total};
    }

    /// Any thread.
    void request_redraw() noexcept {
        if (!redraw_posted_.exchange(true, std::memory_order_acq_rel)) {
            const HWND h = atomic_hwnd_.load(std::memory_order_acquire);
            if (!h || !PostMessageW(h, WM_APP_REDRAW, 0, 0)) {
                redraw_posted_.store(false, std::memory_order_release);
            }
        }
    }

    void report(Job& job, std::wstring_view line, bool failed = false) {
        std::wstring clean = trim(line);
        if (clean.empty()) return;
        {
            const std::scoped_lock lk{job.m};
            job.log = std::move(clean);
            job.failed = failed;
        }
        request_redraw();
    }

    void report_progress(Job& job, uint64_t done, uint64_t total) {
        {
            const std::scoped_lock lk{job.m};
            job.done = done;
            job.total = total;
        }
        request_redraw();
    }

    /// Runs `work` on the job's thread, then `finished` back on the UI thread.
    void run_job(Job& job, std::function<void(const std::stop_token&)> work, std::function<void()> finished) {
        if (job.busy) return;
        if (job.thread.joinable()) job.thread.join();
        job.busy = true;
        ++sh_.background_jobs;
        {
            const std::scoped_lock lk{job.m};
            job.log = L"Starting…";
            job.failed = false;
            job.done = job.total = 0;
        }
        invalidate();
        job.thread = std::jthread([this, &job, work = std::move(work), finished = std::move(finished)](const std::stop_token& stop) {
            work(stop);
            sh_.call([this, &job, finished] {
                job.busy = false;
                --sh_.background_jobs;
                {
                    const std::scoped_lock lk{job.m};
                    job.done = job.total = 0;
                }
                finished();
                if (sh_.visibility_changed) sh_.visibility_changed();
                invalidate();
            });
        });
    }

    struct VenvJobInputs {
        std::string python_version;
        std::string venv_dir;
        std::string torch_pip_args;
        std::string torch_backend;
        std::string rocm_arch;
        std::string cuda_version;
        fs::path base_python;
    };

    VenvJobInputs venv_job_inputs() const {
        return {
            .python_version = sh_.settings.python_version,
            .venv_dir = sh_.settings.venv_dir,
            .torch_pip_args = sh_.settings.torch_pip_args,
            .torch_backend = sh_.settings.torch_backend,
            .rocm_arch = sh_.settings.rocm_arch,
            .cuda_version = sh_.settings.cuda_version,
            .base_python = find_base_python(),
        };
    }

    void run_venv_task(std::function<void(const std::stop_token&)> work) {
        run_job(venv_job_, std::move(work), [this] {
            probe_venv();
            sh_.engine.encoder().retry(); // the text model export needs this environment
        });
    }

    void append_venv_log(std::wstring_view line) { report(venv_job_, line); }

    void start_update_check(bool manual) {
        if (sh_.test_mode || sh_.update_checking || update_job_.busy) return;
        if (!manual && !should_auto_check_updates(sh_.settings.auto_check_updates, sh_.update_state.last_check_unix, unix_now())) {
            return;
        }
        if (update_check_thread_.joinable()) update_check_thread_.join();
        sh_.update_checking = true;
        ++sh_.background_jobs;

        UpdateState st = sh_.update_state;
        st.last_check_unix = unix_now();
        save_update_state(st);
        sh_.update_state.last_check_unix = st.last_check_unix;
        invalidate();

        update_check_thread_ = std::jthread([this, st = std::move(st), manual](const std::stop_token& stop) mutable {
            bool is_newer = false;
            const bool ok = check_latest_release(st, is_newer, stop);
            if (stop.stop_requested()) return;
            sh_.call([this, st = std::move(st), ok, is_newer, manual] mutable {
                sh_.update_checking = false;
                --sh_.background_jobs;
                if (ok && is_newer) {
                    const std::string ver_label = st.latest_tag.empty() ? ulp::str::concat_strings("v", st.latest_version) : st.latest_tag;
                    if (st.notified_version != st.latest_version) {
                        st.notified_version = st.latest_version;
                        save_update_state(st);
                        if (HWND launcher = find_launcher()) {
                            send_cmd(launcher, Cmd::ShowUpdateBalloon, std::as_bytes(std::span{ver_label.data(), ver_label.size()}));
                        }
                    }
                    sh_.notify("info", "Updates",
                               ulp::str::concat_strings("Update available: ", ver_label),
                               ulp::str::concat_strings("usyseek ", ver_label, " is available on GitHub. Open Settings -> About to download and install it."),
                               "app-update");
                } else if (ok && !is_newer) {
                    sh_.clear_notification_key("Updates", "app-update");
                } else if (!ok && manual) {
                    sh_.notify("warning", "Updates", "Update check failed",
                               st.last_error.empty() ? "Could not reach GitHub releases." : st.last_error,
                               "app-update-check");
                }
                sh_.update_state = std::move(st);
                if (sh_.visibility_changed) sh_.visibility_changed();
                if (sh_.redraw_all) sh_.redraw_all();
            });
        });
    }

    void start_update_install() {
        if (update_job_.busy) {
            update_job_.thread.request_stop();
            return;
        }
        if (sh_.indexer_running || !sh_.has_update_available() || sh_.update_state.asset_url.empty()) return;

        UpdateState st = sh_.update_state;
        const auto staged_root = std::make_shared<fs::path>();
        const auto stage_ok = std::make_shared<bool>(false);

        run_job(update_job_,
                [this, st = std::move(st), staged_root, stage_ok](const std::stop_token& stop) {
                    try {
                        std::wstring err;
                        *stage_ok = download_and_stage_update(
                            st, *staged_root, err,
                            [this](std::wstring_view msg) { report(update_job_, msg); },
                            [this](uint64_t done, uint64_t total) { report_progress(update_job_, done, total); },
                            stop);
                        report_progress(update_job_, 0, 0);
                        if (!*stage_ok) {
                            report(update_job_, err, !stop.stop_requested());
                        }
                    } catch (const std::exception& e) {
                        *stage_ok = false;
                        report_progress(update_job_, 0, 0);
                        report(update_job_, to_wide(e.what()), true);
                    }
                },
                [this, staged_root, stage_ok] {
                    if (!*stage_ok) return;
                    const HWND launcher = find_launcher();
                    DWORD wait_pid = GetCurrentProcessId();
                    if (launcher) GetWindowThreadProcessId(launcher, &wait_pid);

                    bool uac_cancelled = false;
                    std::wstring err;
                    if (!launch_staged_updater(*staged_root, exe_dir(), wait_pid, true, uac_cancelled, err)) {
                        if (uac_cancelled) {
                            sh_.notify("warning", "Updates", "Update requires administrator permission",
                                       concat_utf8(
                                           "Administrator permission (UAC) was cancelled, so the update could not be applied to ",
                                           exe_dir(), ". Accept the UAC prompt to finish installing the update."),
                                       "app-update-uac");
                        } else {
                            sh_.notify("error", "Updates", "Failed to apply update", to_utf8(err), "app-update-apply");
                        }
                        report(update_job_, err, true);
                        return;
                    }

                    sh_.clear_notification_key("Updates", "app-update-uac");
                    sh_.clear_notification_key("Updates", "app-update-apply");
                    if (launcher) send_cmd(launcher, Cmd::Quit);
                    PostQuitMessage(0);
                });
    }

    // ------------------------------------------------------------------------------------------
    // Model download (Hugging Face)
    // ------------------------------------------------------------------------------------------

    void notify_async(std::string level, std::string source, std::string title, std::string detail, std::string key = {}) {
        sh_.call([this, level = std::move(level), source = std::move(source), title = std::move(title),
                  detail = std::move(detail), key = std::move(key)] mutable {
            sh_.notify(std::move(level), std::move(source), std::move(title), std::move(detail), std::move(key));
        });
    }

    /// Default Hugging Face repository for known models (PE models under timm/, Mistral under mistralai/).
    [[nodiscard]] std::string default_repo() const { return default_repo_for(sh_.settings.model_name); }

    /// "owner/name", nothing that could change the URL it is pasted into.
    static bool valid_repo(std::string_view repo) noexcept {
        const auto slash = repo.find('/');
        if (slash == std::string_view::npos || slash == 0 || slash + 1 >= repo.size() || repo.find('/', slash + 1) != std::string_view::npos) return false;
        if (repo.contains("..")) return false;
        return std::ranges::all_of(repo, [](unsigned char c) { return std::isalnum(c) != 0 || c == '/' || c == '-' || c == '_' || c == '.'; });
    }

    /// Fetches whatever the selected model is missing and stores it under the names the app looks for:
    /// tokenizer.json -> <model>-tokenizer.json, optional config.json -> <model>-config.json,
    /// and open_clip_model.safetensors / model.safetensors -> <model>.safetensors.
    void download_model(const std::stop_token& stop, const std::string& repo, const fs::path& dir, const std::string& name) {
        std::error_code ec;
        fs::create_directories(dir, ec);
        if (ec) {
            const std::wstring msg = concat_wide(L"Cannot create model folder: ", ec.message());
            report(model_job_, msg, true);
            notify_async("error", "Model", "Model download failed", to_utf8(msg), "model-download");
            return;
        }
        const std::wstring base = concat_wide(L"https://huggingface.co/", repo, L"/resolve/main/");
        const fs::path tok_local = dir / concat_wide(name, L"-tokenizer.json");
        const fs::path cfg_local = dir / concat_wide(name, L"-config.json");
        const fs::path weights_local = dir / concat_wide(name, L".safetensors");

        const auto fetch_file = [&](std::wstring_view remote, const fs::path& local) -> http::Result {
            report(model_job_, concat_wide(L"Downloading ", remote, L" from ", repo, L"…"));
            const http::Result r = http::download(ulp::str::concat_strings(base, remote), local,
                                                  [this](uint64_t done, uint64_t total) { report_progress(model_job_, done, total); }, stop);
            report_progress(model_job_, 0, 0);
            return r;
        };
        const auto fail_download = [&](std::wstring_view remote, const http::Result& r) {
            if (r.cancelled) {
                report(model_job_, L"Download cancelled — it continues from where it stopped next time.");
                return;
            }
            const std::wstring msg = concat_wide(remote, L" from ", repo, L": ", r.error);
            report(model_job_, msg, true);
            notify_async("error", "Model", "Model download failed", to_utf8(msg), "model-download");
        };

        // 1. Tokenizer (required; always store per-model so different model families never collide)
        if (!fs::exists(tok_local, ec)) {
            const http::Result r = fetch_file(L"tokenizer.json", tok_local);
            if (!r.ok) {
                fail_download(L"tokenizer.json", r);
                return;
            }
        }

        // 2. Model config (optional — used to detect model_type such as mistral_contrastive)
        if (!fs::exists(cfg_local, ec)) {
            const http::Result r = fetch_file(L"config.json", cfg_local);
            if (r.cancelled) {
                fail_download(L"config.json", r);
                return;
            }
            if (!r.ok && r.status != 404) {
                // Clean up any partial file; non-404 errors on optional config shouldn't block open_clip models,
                // unless this is a known HF-config model.
                fs::remove(concat_wide(cfg_local, L".part"), ec);
                if (const BuiltinModel* b = find_builtin_model(name); b && b->primary_weights == L"model.safetensors") {
                    fail_download(L"config.json", r);
                    return;
                }
            } else if (!r.ok) {
                fs::remove(concat_wide(cfg_local, L".part"), ec);
            }
        }

        // 3. Weights (try preferred filename first, fall back to the alternate HF safetensors name on 404)
        if (!fs::exists(weights_local, ec)) {
            bool prefer_model_safetensors = false;
            if (const BuiltinModel* b = find_builtin_model(name)) {
                prefer_model_safetensors = (b->primary_weights == L"model.safetensors");
            }
            if (!prefer_model_safetensors) {
                if (const auto cfg_bytes = ulp::fs::read_as_bytes(cfg_local)) {
                    prefer_model_safetensors = cfg_bytes->contains("mistral_contrastive");
                }
            }
            const std::wstring_view primary = prefer_model_safetensors ? L"model.safetensors" : L"open_clip_model.safetensors";
            const std::wstring_view fallback = prefer_model_safetensors ? L"open_clip_model.safetensors" : L"model.safetensors";

            http::Result r = fetch_file(primary, weights_local);
            if (!r.ok && !r.cancelled && r.status == 404) {
                fs::remove(concat_wide(weights_local, L".part"), ec);
                r = fetch_file(fallback, weights_local);
                if (!r.ok) {
                    fail_download(fallback, r);
                    return;
                }
            } else if (!r.ok) {
                fail_download(primary, r);
                return;
            }
        }
        report(model_job_, concat_wide(L"Saved as ", name, L".safetensors and ", name, L"-tokenizer.json in ", dir));
    }

    void start_model_download_for(std::string repo, std::string name) {
        if (model_job_.busy) {
            model_job_.thread.request_stop();
            return;
        }
        // A pasted model page URL works too
        for (const std::string_view prefix : {"https://huggingface.co/", "http://huggingface.co/", "huggingface.co/"}) {
            if (repo.starts_with(prefix)) repo.erase(0, prefix.size());
        }
        while (repo.ends_with('/')) repo.pop_back();
        if (repo.empty()) repo = default_repo_for(name);
        if (!valid_repo(repo)) {
            {
                const std::scoped_lock lk{model_job_.m};
                model_job_.log = L"Enter the repository as owner/name, e.g. timm/PE-Core-L-14-336 or mistralai/Mistral-Multimodal-Embed-1B";
                model_job_.failed = true;
            }
            model_job_target_ = name;
            invalidate();
            return;
        }
        model_job_target_ = name;
        run_job(model_job_,
                [this, repo = std::move(repo), dir = fs::path{to_wide(sh_.settings.model_dir)}, name = std::move(name)](const std::stop_token& stop) {
                    download_model(stop, repo, dir, name);
                },
                [this] {
                    scan_models();
                    sh_.engine.encoder().retry();
                });
    }

    void start_model_download() {
        start_model_download_for(to_utf8(trim(repo_field_.text)), sh_.settings.model_name);
    }

    bool exec_logged(const fs::path& exe, std::span<const std::wstring_view> args) {
        std::wstring full = ulp::str::concat_strings(L"\"", exe.wstring(), L"\"");
        std::wstring disp = exe.filename().wstring();
        for (const std::wstring_view a : args) {
            append_to(full, L" \"", a, L"\"");
            append_to(disp, L" ", a);
        }
        append_venv_log(ulp::str::concat_strings(L"> ", disp));
        const auto on_line = [this](std::string_view out) { append_venv_log(to_wide(out)); };
        const auto res = ulp::win::proc::run_process<{.allow_visible_windows = false, .capture_stdout = false, .capture_stderr = false}>(
            ulp::win::proc::process_settings{
                .commandline = full,
                .on_stdout_line = on_line,
                .on_stderr_line = on_line,
            });
        if (res.status != 0) {
            report(venv_job_, ulp::str::concat_strings(disp, L" exited with code ", to_fixed_wstr(res.status)), true);
            return false;
        }
        return true;
    }

    fs::path find_base_python() const {
        if (!sh_.settings.base_python.empty() && fs::exists(to_wide(sh_.settings.base_python))) {
            return to_wide(sh_.settings.base_python);
        }
        if (venv_.portable && fs::exists(venv_.python_exe)) return venv_.python_exe;
        if (!venv_.home.empty() && fs::exists(fs::path{venv_.home} / L"python.exe")) {
            return fs::path{venv_.home} / L"python.exe";
        }
        const fs::path py_root = fs::path{known_folder(FOLDERID_LocalAppData)} / L"Programs" / L"Python";
        for (const wchar_t* ver : {L"Python314", L"Python313", L"Python312", L"Python311", L"Python310"}) {
            const fs::path candidate = py_root / ver / L"python.exe";
            if (fs::exists(candidate)) return candidate;
        }
        return L"python.exe";
    }

    // ------------------------------------------------------------------------------------------
    // Portable Python from NuGet (python package = full CPython with pip/venv, no installer)
    // ------------------------------------------------------------------------------------------

    static std::vector<int> parse_ver(std::string_view v) {
        std::vector<int> out;
        int cur = 0;
        bool any = false;
        for (const char c : v) {
            if (c >= '0' && c <= '9') {
                cur = (cur * 10) + (c - '0');
                any = true;
            } else if (c == '.') {
                out.push_back(cur);
                cur = 0;
                any = false;
            } else {
                break;
            }
        }
        if (any) out.push_back(cur);
        return out;
    }

    /// Resolves "3.14" to the newest stable 3.14.x on NuGet; exact versions ("3.12.2") pass through if listed.
    std::optional<std::string> resolve_nuget_python(const std::string& want) {
        const std::wstring wwant = to_wide(want);
        append_venv_log(ulp::str::concat_strings(L"Querying NuGet for Python ", wwant, L"…"));
        const auto body = http::get(L"https://api.nuget.org/v3-flatcontainer/python/index.json");
        if (!body) {
            report(venv_job_, L"Could not reach api.nuget.org", true);
            notify_async("error", "Venv", "NuGet lookup failed", "Could not reach api.nuget.org.", "venv-setup");
            return std::nullopt;
        }
        NugetVersionIndex idx;
        if (glz::read<JSON_READ>(idx, *body)) {
            report(venv_job_, L"Unexpected response from NuGet", true);
            notify_async("error", "Venv", "NuGet lookup failed", "Unexpected JSON response from api.nuget.org.", "venv-setup");
            return std::nullopt;
        }
        const bool exact = std::ranges::count(want, '.') >= 2 || want.contains('-');
        if (exact) {
            if (std::ranges::find(idx.versions, want) != idx.versions.end()) return want;
            const std::wstring msg = ulp::str::concat_strings(L"Python ", wwant, L" is not published on NuGet");
            report(venv_job_, msg, true);
            notify_async("error", "Venv", "Requested Python version unavailable", to_utf8(msg), "venv-setup");
            return std::nullopt;
        }
        const std::string prefix = ulp::str::concat_strings(want, ".");
        std::optional<std::string> best;
        for (const auto& v : idx.versions) {
            if (!v.starts_with(prefix) || v.contains('-')) continue; // stable only
            if (!best || parse_ver(v) > parse_ver(*best)) best = v;
        }
        if (!best) {
            const std::wstring msg = ulp::str::concat_strings(L"No stable Python ", wwant, L".x release on NuGet");
            report(venv_job_, msg, true);
            notify_async("error", "Venv", "Requested Python version unavailable", to_utf8(msg), "venv-setup");
        }
        return best;
    }

    void download_portable_python(const VenvJobInputs& in, const std::stop_token& stop) {
        const std::string want = in.python_version.empty() ? "3.14" : in.python_version;
        const auto ver = resolve_nuget_python(want);
        if (!ver) return;

        const std::wstring wver = to_wide(*ver);
        const fs::path root = data_dir() / ulp::str::concat_strings(L"python-", wver);
        const fs::path pkg = data_dir() / ulp::str::concat_strings(L"python.", wver, L".nupkg");
        std::error_code ec;

        if (!fs::exists(root / L"tools" / L"python.exe", ec)) {
            const std::wstring url = ulp::str::concat_strings(L"https://api.nuget.org/v3-flatcontainer/python/", wver, L"/python.", wver, L".nupkg");
            append_venv_log(ulp::str::concat_strings(L"Downloading Python ", wver, L" from NuGet…"));
            const http::Result dl = http::download(url, pkg, [this](uint64_t done, uint64_t total) { report_progress(venv_job_, done, total); }, stop);
            report_progress(venv_job_, 0, 0);
            if (!dl.ok) {
                if (dl.cancelled) {
                    append_venv_log(L"Download cancelled.");
                } else {
                    const std::wstring msg = ulp::str::concat_strings(L"Download failed: ", dl.error);
                    report(venv_job_, msg, true);
                    notify_async("error", "Venv", "Portable Python download failed", to_utf8(msg), "venv-setup");
                }
                return;
            }

            // .nupkg is a zip; Windows 10+ ships bsdtar which extracts zips natively
            append_venv_log(L"Extracting…");
            fs::remove_all(root, ec);
            if (ec) {
                const std::wstring msg = concat_wide(L"Failed to clear old Python folder: ", ec.message());
                report(venv_job_, msg, true);
                notify_async("error", "Venv", "Portable Python extraction failed", to_utf8(msg), "venv-setup");
                return;
            }
            fs::create_directories(root, ec);
            if (ec) {
                const std::wstring msg = concat_wide(L"Failed to create Python folder: ", ec.message());
                report(venv_job_, msg, true);
                notify_async("error", "Venv", "Portable Python extraction failed", to_utf8(msg), "venv-setup");
                return;
            }
            const std::wstring pkg_w = pkg.wstring();
            const std::wstring root_w = root.wstring();
            const bool tar_ok = exec_logged(system_tar_path(), make_array<std::wstring_view>(L"-xf", pkg_w, L"-C", root_w, L"tools"));
            fs::remove(pkg, ec);
            if (!tar_ok || !fs::exists(root / L"tools" / L"python.exe", ec)) {
                report(venv_job_, L"Extraction failed: tools\\python.exe missing", true);
                notify_async("error", "Venv", "Portable Python extraction failed",
                             "tar.exe could not extract tools\\python.exe from the NuGet package.", "venv-setup");
                return;
            }
        } else {
            append_venv_log(ulp::str::concat_strings(L"Python ", wver, L" already downloaded, reusing it."));
        }

        // Packages install straight into the portable interpreter (no venv)
        const fs::path py = root / L"tools" / L"python.exe";
        if (!exec_logged(py, make_array<std::wstring_view>(L"-m", L"ensurepip", L"--upgrade"))) {
            notify_async("error", "Venv", "ensurepip failed", "Could not bootstrap pip inside portable Python.", "venv-setup");
            return;
        }
        std::string venv_dir = to_utf8(root.wstring());
        sh_.call([this, venv_dir = std::move(venv_dir)] mutable {
            sh_.settings.venv_dir = std::move(venv_dir);
            sh_.save();
            probe_venv();
            invalidate();
        });
        install_packages_into(in, py);
    }

    void install_packages_in_worker(const VenvJobInputs& in) {
        const VenvInfo info = read_venv(to_wide(in.venv_dir));
        if (!info.exists || !fs::exists(info.python_exe)) {
            const std::wstring msg = L"python.exe not found — create a venv or download a portable Python first.";
            report(venv_job_, msg, true);
            notify_async("error", "Venv", "Python environment not found", to_utf8(msg), "venv-setup");
            return;
        }
        install_packages_into(in, info.python_exe);
    }

    void install_packages_into(const VenvJobInputs& in, const fs::path& py) {
        if (!exec_logged(py, make_array<std::wstring_view>(L"-m", L"pip", L"install", L"--upgrade", L"pip"))) {
            notify_async("error", "Venv", "pip upgrade failed", "pip exited with an error while upgrading itself.", "venv-setup");
            return;
        }
        bool torch_ok = true;
        const std::wstring custom_args = trim(to_wide(in.torch_pip_args));
        if (!custom_args.empty()) {
            int argc = 0;
            LPWSTR* argv = CommandLineToArgvW(custom_args.c_str(), &argc);
            static constexpr std::array<std::wstring_view, 4> base_args = {L"-m", L"pip", L"install", L"--upgrade"};
            std::vector<std::wstring_view> args;
            args.reserve(base_args.size() + (argv && argc > 0 ? static_cast<size_t>(argc) : 0));
            args.insert(args.end(), base_args.begin(), base_args.end());
            for (int i = 0; argv && i < argc; ++i) args.emplace_back(argv[i]);
            torch_ok = exec_logged(py, args);
            if (argv) LocalFree(static_cast<HLOCAL>(argv));
        } else if (in.torch_backend == "manual") {
            append_venv_log(L"Manual PyTorch mode: skipping Torch install, installing requirements.txt…");
        } else if (in.torch_backend == "rocm") {
            const std::wstring arch = to_wide(in.rocm_arch.empty() ? "gfx1030" : in.rocm_arch);
            const std::wstring pkg_torch = ulp::str::concat_strings(L"torch[device-", arch, L"]");
            const std::wstring pkg_tv = ulp::str::concat_strings(L"torchvision[device-", arch, L"]");
            const std::wstring pkg_rocm = ulp::str::concat_strings(L"rocm[libraries,device-", arch, L"]");
            torch_ok = exec_logged(py, make_array<std::wstring_view>(L"-m", L"pip", L"install", L"--upgrade", L"--index-url", L"https://stable.repo.amd.com/rocm/whl-next/",
                                                                     pkg_torch, pkg_tv, pkg_rocm));
        } else if (in.torch_backend == "cuda") {
            const std::wstring idx_url = to_wide(torch_index_url("cuda", in.cuda_version));
            torch_ok = exec_logged(py, make_array<std::wstring_view>(L"-m", L"pip", L"install", L"--upgrade", L"--index-url", idx_url,
                                                                     L"torch", L"torchvision"));
        } else {
            const std::wstring idx_url = to_wide(torch_index_url("cpu", ""));
            torch_ok = exec_logged(py, make_array<std::wstring_view>(L"-m", L"pip", L"install", L"--upgrade", L"--index-url", idx_url,
                                                                     L"torch", L"torchvision"));
        }
        if (!torch_ok) {
            report(venv_job_, L"PyTorch installation failed — check settings and retry.", true);
            notify_async("error", "Venv", "PyTorch installation failed",
                         ulp::str::concat_strings("pip failed to install PyTorch (", in.torch_backend, "). Check Settings -> Python Environment."), "venv-setup");
            return;
        }
        fs::path req = exe_dir() / L"python" / L"requirements.txt";
        if (!fs::exists(req)) {
            if (auto found = find_upwards(L"python\\requirements.txt")) req = *found;
        }
        bool req_ok = false;
        if (fs::exists(req)) {
            const std::wstring req_w = req.wstring();
            req_ok = exec_logged(py, make_array<std::wstring_view>(L"-m", L"pip", L"install", L"--upgrade", L"-r", req_w));
        } else {
            append_venv_log(L"requirements.txt not found; installing fallback package list…");
            req_ok = exec_logged(py, make_array<std::wstring_view>(L"-m", L"pip", L"install", L"--upgrade", L"open-clip-torch", L"timm", L"safetensors", L"onnx", L"onnxscript"));
        }
        if (!req_ok) {
            report(venv_job_, L"Package installation failed — see error above.", true);
            notify_async("error", "Venv", "Python package installation failed",
                         "pip exited with an error while installing open_clip / ONNX dependencies.", "venv-setup");
            return;
        }
        append_venv_log(L"Packages up to date.");
    }

    // ------------------------------------------------------------------------------------------
    // Input & scrolling
    // ------------------------------------------------------------------------------------------

    [[nodiscard]] float view_height() const {
        return std::max(1.0f, target_.size().height - tabs_height(target_.size().width) - 1.0f);
    }
    [[nodiscard]] float max_scroll() const {
        return std::max(0.0f, content_h_ - view_height());
    }

    [[nodiscard]] static bool matches_path_filter(std::wstring_view haystack, std::wstring_view needle) noexcept {
        if (needle.empty()) return true;
        const auto norm = [](wchar_t c) noexcept -> wchar_t {
            if (c == L'/') return L'\\';
            return static_cast<wchar_t>(std::towlower(static_cast<wint_t>(c)));
        };
        const auto it = std::ranges::search(haystack, needle, [&](wchar_t a, wchar_t b) noexcept {
            return norm(a) == norm(b);
        });
        return !it.empty();
    }

    void draw_filter_box(Canvas& cv, D2D1_RECT_F r, TextField& field, int field_id, int clear_id,
                         size_t matched, size_t total) const {
        draw_well(cv, r, 8.0f, true, active_field_ == &field);
        const float h = r.bottom - r.top;
        const bool has_text = !field.text.empty();
        cv.icon(glyph::search, rect(r.left + 8.0f, r.top, 20.0f, h),
                has_text || active_field_ == &field ? cv.theme().primary : cv.theme().outline, Font::IconSmall);
        float right_pad = 10.0f;
        if (has_text) {
            FixedWString<48> count_txt;
            count_txt.assign(format_count(matched));
            count_txt.append(L" / ");
            count_txt.append(format_count(total));
            const float cw = cv.measure(count_txt, Font::Caption) + 8.0f;
            const D2D1_RECT_F cr = rect(r.right - 28.0f - cw, r.top, cw, h);
            cv.text(count_txt, cr, Font::Caption, matched == 0 ? cv.theme().amber : cv.theme().outline, Align::Right);
            const D2D1_RECT_F xr = rect(r.right - 28.0f, r.top + ((h - 24.0f) * 0.5f), 24.0f, 24.0f);
            const float ha = hover_alpha(clear_id, 0);
            if (ha > 0.002f) {
                cv.fill_round(xr, offset_radius(cv.theme().button_radius, -2.0f), with_alpha(cv.theme().on_surface, 0.10f * ha));
            }
            cv.icon(glyph::close, xr, lerp_color(cv.theme().outline, cv.theme().on_surface, ha), Font::IconSmall);
            cv.hit(xr, clear_id);
            right_pad = 30.0f + cw;
        }
        const D2D1_RECT_F tr = D2D1::RectF(r.left + 30.0f, r.top + 2.0f, std::max(r.left + 32.0f, r.right - right_pad), r.bottom - 2.0f);
        field.draw(cv, tr, Font::Mono, cv.theme().on_surface, cv.theme().outline);
        const D2D1_RECT_F hit_r = has_text ? D2D1::RectF(r.left, r.top, r.right - 28.0f, r.bottom) : r;
        cv.hit(hit_r, field_id);
    }

    [[nodiscard]] static bool is_text_field_id(int id) noexcept {
        switch (id) {
            case IdIncludeFilterField:
            case IdExcludeField:
            case IdExcludeFilterField:
            case IdModelField:
            case IdRepoField:
            case IdBatchField:
            case IdStaleNotifyField:
            case IdStaleRepeatField:
            case IdArchField:
            case IdCudaField:
            case IdTorchField:
            case IdPyVerField: return true;
            default: return false;
        }
    }

    [[nodiscard]] static std::pair<int, int> visual_hover(int id, int idx) noexcept {
        if (is_text_field_id(id) || id == IdLockedExclude) return {IdNone, 0};
        return {id, idx};
    }

    [[nodiscard]] static bool rect_equal(D2D1_RECT_F a, D2D1_RECT_F b) noexcept {
        return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
    }

    void queue_hover_dirty(std::vector<D2D1_RECT_F>& out, int id, int idx, bool& force_full) const {
        if (id == IdNone) return;
        if (id == IdScrollbar) {
            if (scroll_thumb_.right > scroll_thumb_.left && scroll_thumb_.bottom > scroll_thumb_.top) {
                out.push_back(D2D1::RectF(scroll_thumb_.left - 4.0f, scroll_thumb_.top - 2.0f,
                                          scroll_thumb_.right + 2.0f, scroll_thumb_.bottom + 2.0f));
            }
            return;
        }
        bool found = false;
        for (const Hit& h : hits_) {
            if (h.id == id && h.index == idx) {
                out.push_back(h.r);
                found = true;
            }
        }
        if (!found) force_full = true;
    }

    void queue_hover_dirty(int id, int idx) {
        queue_hover_dirty(pending_dirty_, id, idx, full_dirty_);
    }

    void start_anim() noexcept {
        if (!live_visible()) return;
        if (!anim_active_) last_anim_ = std::chrono::steady_clock::now();
        anim_active_ = true;
        usylibpp::ui::wake_vsync_loop(hwnd_);
    }

    bool step_anim() {
        const auto now = std::chrono::steady_clock::now();
        const float raw_dt = std::clamp(std::chrono::duration<float>(now - last_anim_).count(), 0.001f, 0.05f);
        const float dt = sh_.sys_prefs.animations_enabled ? raw_dt : 10.0f;
        last_anim_ = now;
        bool moving = false;
        const DirectManipulationDelta dm = direct_manip_.update();
        if (dm.dy != 0.0f) {
            const float s = target_.scale();
            const float ms = max_scroll();
            const float next = std::clamp(scroll_ + (dm.dy / s), 0.0f, ms);
            const bool hit_bound = (next == scroll_) && ((dm.dy < 0.0f && scroll_ <= 0.0f) || (dm.dy > 0.0f && scroll_ >= ms));
            scroll_ = next;
            target_scroll_ = next;
            if (hit_bound && direct_manip_.in_inertia()) {
                direct_manip_.stop();
            }
        }
        if (direct_manip_.active()) moving = true;
        const float d = target_scroll_ - scroll_;
        if (std::abs(d) < 0.1f) {
            scroll_ = target_scroll_;
        } else {
            scroll_ += d * (1.0f - std::exp(-dt * 22.0f));
            if (std::abs(target_scroll_ - scroll_) < 0.1f) {
                scroll_ = target_scroll_;
            } else {
                moving = true;
            }
        }
        if (tab_anim_.step(dt)) moving = true;
        if (sw_hotkey_.step(dt)) moving = true;
        if (sw_startup_.step(dt)) moving = true;
        if (sw_hide_focus_.step(dt)) moving = true;
        if (sw_hw_accel_.step(dt)) moving = true;
        if (sw_auto_update_.step(dt)) moving = true;
        if (hover_.step(dt)) moving = true;
        if (tooltip_.step(dt)) moving = true;
        return moving;
    }

    void sync_switch_targets(bool animate) noexcept {
        sw_hotkey_.set(sh_.settings.hotkey_enabled ? 1.0f : 0.0f, animate);
        sw_startup_.set(startup_enabled_ ? 1.0f : 0.0f, animate);
        sw_hide_focus_.set(sh_.settings.hide_on_focus_loss ? 1.0f : 0.0f, animate);
        sw_hw_accel_.set(sh_.settings.hardware_acceleration ? 1.0f : 0.0f, animate);
        sw_auto_update_.set(sh_.settings.auto_check_updates ? 1.0f : 0.0f, animate);
    }

    void update_switch_anims() noexcept {
        const bool animate = visible() && !sh_.test_mode;
        sync_switch_targets(animate);
        if (animate) start_anim();
    }

    void snap_anims() noexcept {
        scroll_ = target_scroll_;
        tab_anim_.snap(tab_anim_.target);
        sw_hotkey_.snap(sw_hotkey_.target);
        sw_startup_.snap(sw_startup_.target);
        sw_hide_focus_.snap(sw_hide_focus_.target);
        sw_hw_accel_.snap(sw_hw_accel_.target);
        sw_auto_update_.snap(sw_auto_update_.target);
    }

    [[nodiscard]] float switch_anim_value(int id, bool fallback_on) const noexcept {
        switch (id) {
            case IdToggleHotkey: return std::clamp(sw_hotkey_.value, 0.0f, 1.0f);
            case IdToggleStartup: return std::clamp(sw_startup_.value, 0.0f, 1.0f);
            case IdToggleHideFocus: return std::clamp(sw_hide_focus_.value, 0.0f, 1.0f);
            case IdToggleHwAccel: return std::clamp(sw_hw_accel_.value, 0.0f, 1.0f);
            case IdToggleAutoUpdate: return std::clamp(sw_auto_update_.value, 0.0f, 1.0f);
            default: return fallback_on ? 1.0f : 0.0f;
        }
    }

    bool send_launcher_or_notify(Cmd cmd, const char* action) {
        if (send_to_launcher(cmd)) return true;
        sh_.notify("error", "Launcher", ulp::str::concat_strings("Could not ", action),
            "The usyseek.exe background launcher is not running or could not be reached.", "launcher-ipc");
        return false;
    }

    bool confirm_and_set_model(const std::string& next_model) {
        if (next_model.empty() || next_model == sh_.settings.model_name) return true;
        if (in_modal_) return false;
        in_modal_ = true;
        std::wstring msg = concat_wide(
            L"Switch embedding model from '", sh_.settings.model_name, L"' to '", next_model, L"'?\n\n");
        if (sh_.indexer_running) {
            append_to(msg,
                      L"Indexing is currently active in '", sh_.settings.model_name,
                      L"'. Switching does not stop it, and new searches/indexing for '", next_model,
                      L"' will use a separate collection.\n\n");
        }
        append_to(msg,
                  L"Each model uses its own Qdrant collection, so you will need to download (if missing) and index files for '",
                  next_model, L"' before searching with it.");
        const bool ok = confirm_box(hwnd_, L"Change Embedding Model", msg);
        in_modal_ = false;
        if (!ok) {
            model_field_.set(to_wide(sh_.settings.model_name));
            invalidate();
            return false;
        }
        sh_.settings.model_name = next_model;
        model_field_.set(to_wide(next_model));
        repo_field_.set(L""); // the repository belonged to the previous model
        scan_models();
        sh_.save();
        if (sh_.settings_changed) sh_.settings_changed();
        refresh_db_collections();
        return true;
    }

    void commit_fields() {
        bool changed = false;
        const std::string m = to_utf8(trim(model_field_.text));
        if (!m.empty() && m != sh_.settings.model_name) {
            confirm_and_set_model(m);
        }
        const std::string a = to_utf8(trim(arch_field_.text));
        if (!a.empty() && a != sh_.settings.rocm_arch) {
            sh_.settings.rocm_arch = a;
            changed = true;
        }
        const std::string cu = to_utf8(trim(cuda_field_.text));
        if (!cu.empty()) {
            const std::string norm = normalize_cuda_version(cu);
            std::string cu_lower = cu;
            std::ranges::transform(cu_lower, cu_lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (norm != cu_lower) {
                sh_.notify("warning", "Settings", ulp::str::concat_strings("Invalid CUDA tag '", cu, "'"),
                    ulp::str::concat_strings("Expected format like cu126 or cu130; fell back to '", norm, "'."), "settings-cuda");
            }
            if (norm != sh_.settings.cuda_version) {
                sh_.settings.cuda_version = norm;
                cuda_field_.set(to_wide(norm));
                changed = true;
            }
        }
        const std::string tp = to_utf8(trim(torch_field_.text));
        if (tp != sh_.settings.torch_pip_args) {
            sh_.settings.torch_pip_args = tp;
            changed = true;
        }
        const std::string pv = to_utf8(trim(py_ver_field_.text));
        if (!pv.empty() && pv != sh_.settings.python_version) {
            sh_.settings.python_version = pv;
            changed = true;
        }
        const std::wstring bs_txt = trim(batch_field_.text);
        uint32_t new_bs = 0;
        if (!bs_txt.empty() && _wcsicmp(bs_txt.c_str(), L"auto") != 0) {
            try {
                const long v = std::stol(bs_txt);
                if (v <= 0) {
                    new_bs = sh_.settings.batch_size;
                    sh_.notify("warning", "Settings", concat_utf8("Invalid batch size '", bs_txt, "'"),
                        "Batch size must be a positive number (1..4096) or blank/auto.", "settings-batch");
                } else {
                    new_bs = static_cast<uint32_t>(std::clamp(v, 1L, 4096L));
                    if (v > 4096L) {
                        sh_.notify("warning", "Settings", "Batch size clamped to 4096",
                            ulp::str::concat_strings("Entered batch size ", to_fixed_str(v), " exceeds the 4096 maximum."), "settings-batch");
                    }
                }
            } catch (...) {
                new_bs = sh_.settings.batch_size;
                sh_.notify("warning", "Settings", concat_utf8("Invalid batch size '", bs_txt, "'"),
                    "Could not parse batch size; reverted to previous value.", "settings-batch");
            }
        }
        if (new_bs != sh_.settings.batch_size) {
            sh_.settings.batch_size = new_bs;
            changed = true;
        }
        batch_field_.set(sh_.settings.batch_size > 0 ? to_fixed_wstr(sh_.settings.batch_size).str() : std::wstring{});

        const auto parse_days_field = [&](TextField& tf, uint32_t& dst, const char* label, const char* key) {
            const std::wstring txt = trim(tf.text);
            uint32_t next = 0;
            if (!txt.empty()) {
                try {
                    const long v = std::stol(txt);
                    if (v < 0) {
                        next = dst;
                        sh_.notify("warning", "Settings", concat_utf8("Invalid ", label, " '", txt, "'"),
                            "Value must be 0 or a positive number of days.", key);
                    } else {
                        next = static_cast<uint32_t>(std::clamp(v, 0L, static_cast<long>(MAX_STALE_INDEX_DAYS)));
                    }
                } catch (...) {
                    next = dst;
                    sh_.notify("warning", "Settings", concat_utf8("Invalid ", label, " '", txt, "'"),
                        "Could not parse day count; reverted to previous value.", key);
                }
            }
            if (next != dst) {
                dst = next;
                changed = true;
            }
            tf.set(to_fixed_wstr(dst).str());
        };
        const uint32_t old_stale_notify = sh_.settings.stale_index_notify_days;
        const uint32_t old_stale_repeat = sh_.settings.stale_index_repeat_days;
        parse_days_field(stale_notify_field_, sh_.settings.stale_index_notify_days, "stale index reminder days", "settings-stale-notify");
        parse_days_field(stale_repeat_field_, sh_.settings.stale_index_repeat_days, "stale index repeat days", "settings-stale-repeat");
        if (sh_.settings.stale_index_notify_days == 0) {
            sh_.clear_notification_key("Indexer", "stale-index");
        }
        if (changed) {
            sh_.save();
            if (sh_.settings.stale_index_notify_days != old_stale_notify ||
                sh_.settings.stale_index_repeat_days != old_stale_repeat) {
                (void)send_to_launcher(Cmd::ReloadSettings);
            }
            if (sh_.settings_changed) sh_.settings_changed();
        }
    }

    bool add_exclude(const std::wstring& v) {
        std::vector<std::wstring> existing = locked_excludes();
        for (const auto& e : sh_.settings.exclude_dirs) existing.push_back(to_wide(e));
        if (is_duplicate_path_rule(v, existing)) {
            exclude_error_ = L"That folder is already excluded";
            exclude_error_for_text_ = exclude_field_.text;
            return false;
        }
        exclude_error_.clear();
        sh_.settings.exclude_dirs.push_back(to_utf8(v));
        sh_.save();
        return true;
    }

    void add_exclude_from_field() {
        const std::wstring v = trim(exclude_field_.text);
        if (v.empty()) return;
        const bool wildcard_only = std::ranges::all_of(v, [](wchar_t ch) {
            return ch == L'*' || ch == L'?' || ch == L'\\' || ch == L'/';
        });
        if (wildcard_only) {
            exclude_error_ = L"Exclusion pattern cannot consist solely of wildcards";
            exclude_error_for_text_ = exclude_field_.text;
            invalidate();
            return;
        }
        if (add_exclude(v)) exclude_field_.set(L"");
        invalidate();
    }

    void stop_recording() noexcept {
        if (!recording_hotkey_) return;
        recording_hotkey_ = false;
        send_cmd_value(find_launcher(), Cmd::SuspendHotkey, uint32_t{0});
        sh_.refresh_hotkey_state();
    }

    /// Hands the saved shortcut to the launcher and learns whether it could be registered.
    void reload_launcher_hotkey() {
        send_launcher_or_notify(Cmd::ReloadSettings, "reload hotkey in launcher");
        sh_.refresh_hotkey_state();
        if (sh_.redraw_all) sh_.redraw_all();
    }

    /// Hit regions are recorded while drawing, so a pending repaint is done before a mouse position is resolved.
    void flush() {
        if (dirty_) render();
    }

    void on_lbutton_down(D2D1_POINT_2F p, bool dbl) {
        flush();
        SetFocus(hwnd_);
        const Hit* h = hit_test(hits_, p);
        const int id = h ? h->id : IdNone;
        const int idx = h ? h->index : 0;
        const bool shift = GetKeyState(VK_SHIFT) < 0;

        if (active_field_ && !is_text_field_id(id)) {
            commit_fields();
            active_field_->focused = false;
            active_field_ = nullptr;
            sync_caret_timer(false);
        }
        if (recording_hotkey_ && id != IdRecordHotkey) stop_recording();

        const auto focus_field = [&](TextField& tf) {
            if (active_field_ && active_field_ != &tf) active_field_->focused = false;
            active_field_ = &tf;
            tf.focused = true;
            Canvas cv{target_, sh_.fonts, hits_, sh_.theme};
            tf.click(cv, p.x, shift);
            if (dbl) tf.select_word_at_caret();
            sync_caret_timer();
        };

        switch (id) {
            case IdTab0: set_tab(0); return;
            case IdTab1: set_tab(1); return;
            case IdTab2: set_tab(2); return;
            case IdTab3: set_tab(3); return;
            case IdTestNotif: {
                const bool balloon_sent = send_to_launcher(Cmd::TestNotification);
                sh_.notify(
                    balloon_sent ? "info" : "warning", "Test",
                    "Test notification",
                    balloon_sent
                        ? "Triggered both this in-UI alert and a native Windows tray balloon via usyseek.exe."
                        : "Added this in-UI alert, but usyseek.exe is not running so no Windows tray balloon was shown.",
                    "test-notification");
                break;
            }
            case IdClearAllNotifs:
                sh_.clear_notifications();
                break;
            case IdDismissNotif:
                if (idx >= 0 && std::cmp_less(idx, sh_.notifications.size())) {
                    sh_.dismiss_notification(sh_.notifications[static_cast<size_t>(idx)].id);
                }
                break;
            case IdOpenUpdateAbout:
                set_tab(3);
                return;
            case IdStartStaleIndex:
                if (idx >= 0 && std::cmp_less(idx, sh_.notifications.size())) {
                    sh_.dismiss_notification(sh_.notifications[static_cast<size_t>(idx)].id);
                }
                if (!sh_.indexer_running) {
                    sh_.indexer_stopping = false;
                    send_launcher_or_notify(Cmd::StartIndex, "start indexing");
                    sh_.poll_indexer();
                }
                break;
            case IdToggleIndex:
                if (sh_.indexer_running) {
                    if (!sh_.indexer_stopping) {
                        sh_.indexer_stopping = true;
                        send_launcher_or_notify(Cmd::StopIndex, "stop indexing");
                    }
                } else {
                    sh_.indexer_stopping = false;
                    send_launcher_or_notify(Cmd::StartIndex, "start indexing");
                }
                sh_.poll_indexer();
                break;
            case IdClearDatabase: {
                const std::wstring msg = concat_wide(
                    L"Clear all indexed embeddings and tags in collection '",
                    sh_.settings.model_name, L"'?\n\nYour media files on disk will not be touched.");
                if (!in_modal_) {
                    in_modal_ = true;
                    const bool confirmed = confirm_box(hwnd_, L"Clear Database", msg);
                    in_modal_ = false;
                    if (confirmed) {
                        if (sh_.indexer_running) send_launcher_or_notify(Cmd::StopIndex, "stop indexing");
                        std::string coll = sh_.settings.model_name;
                        sh_.index_state = {};
                        sh_.failed_files.clear();
                        sh_.db_count = 0;
                        sh_.tags.clear();
                        sh_.engine.post_when_ready([this, coll = std::move(coll)](Db& db) mutable {
                            std::error_code ec;
                            fs::remove(failed_path(coll), ec);
                            (void)erase_index_state(coll);
                            std::string drop_err;
                            const bool ok = db.drop_collection(coll, &drop_err);
                            if (ok) {
                                TagStore store;
                                if (store.open(tags_db_path())) (void)store.clear_collection_backfilled(coll);
                            }
                            sh_.call([this, ok, drop_err = std::move(drop_err), coll = std::move(coll)] {
                                if (!ok) {
                                    sh_.notify("error", "Database", ulp::str::concat_strings("Failed to drop Qdrant Edge collection '", coll, "'"), drop_err, "db-drop");
                                }
                                sh_.poll_indexer();
                                sh_.refresh_tags();
                                if (sh_.db_changed) sh_.db_changed();
                                refresh_db_collections();
                                if (sh_.redraw_all) sh_.redraw_all();
                            });
                        });
                    }
                }
                break;
            }
            case IdRefreshDbs:
                refresh_db_collections();
                break;
            case IdUseDbModel:
                if (idx >= 0 && std::cmp_less(idx, db_collections_.size())) {
                    confirm_and_set_model(db_collections_[idx].name);
                }
                break;
            case IdDeleteDb: {
                if (sh_.indexer_running || idx < 0 || std::cmp_greater_equal(idx, db_collections_.size())) break;
                const DbCollectionInfo col = db_collections_[idx];
                const std::wstring count_line = col.count
                    ? ulp::str::concat_strings(format_count(*col.count), *col.count == 1 ? L" indexed file" : L" indexed files")
                    : L"unknown file count";
                const std::wstring msg = concat_wide(
                    L"Delete Qdrant Edge database '", col.name, L"' (",
                    count_line, L", ", format_size(col.bytes),
                    L")?\n\nThis removes all indexed embeddings and tags in that collection. Your media files and downloaded models will not be touched.");
                if (!in_modal_) {
                    in_modal_ = true;
                    const bool confirmed = confirm_box(hwnd_, L"Delete Database Collection", msg);
                    in_modal_ = false;
                    if (confirmed) {
                        const bool is_active = col.name == sh_.settings.model_name;
                        std::error_code ec;
                        fs::remove(failed_path(col.name), ec);
                        (void)erase_index_state(col.name);
                        if (is_active) {
                            sh_.index_state = {};
                            sh_.failed_files.clear();
                            sh_.db_count = 0;
                            sh_.tags.clear();
                        }
                        sh_.engine.post_when_ready([this, coll = col.name, is_active](Db& db) {
                            std::string drop_err;
                            const bool ok = db.drop_collection(coll, &drop_err);
                            if (ok) {
                                TagStore store;
                                if (store.open(tags_db_path())) (void)store.clear_collection_backfilled(coll);
                            }
                            sh_.call([this, ok, drop_err, coll, is_active] {
                                if (!ok) {
                                    sh_.notify("error", "Database", ulp::str::concat_strings("Failed to drop Qdrant Edge collection '", coll, "'"), drop_err, "db-drop");
                                }
                                if (is_active) {
                                    sh_.poll_indexer();
                                    sh_.refresh_tags();
                                    if (sh_.db_changed) sh_.db_changed();
                                }
                                refresh_db_collections();
                                if (sh_.redraw_all) sh_.redraw_all();
                            });
                        });
                    }
                }
                break;
            }
            case IdPruneMissingTags: {
                if (sh_.indexer_running || prune_checking_ || in_modal_) break;
                prune_checking_ = true;
                invalidate();
                sh_.engine.post([this](Db&) {
                    TagStore store;
                    std::string err;
                    std::vector<uint64_t> missing_ids;
                    size_t total_count = 0;
                    bool ok = store.open(tags_db_path(), &err);
                    if (ok) {
                        auto entries = store.list_all(&err);
                        if (!entries) {
                            ok = false;
                        } else {
                            total_count = entries->size();
                            for (const TaggedFileEntry& e : *entries) {
                                const std::wstring wp = to_wide(e.path);
                                if (wp.empty() || GetFileAttributesW(wp.c_str()) == INVALID_FILE_ATTRIBUTES) {
                                    missing_ids.push_back(e.id);
                                }
                            }
                        }
                    }
                    sh_.call([this, ok, err, total_count, missing_ids = std::move(missing_ids)] mutable {
                        prune_checking_ = false;
                        if (!ok) {
                            sh_.notify("error", "Tags", "Failed to read tags.db", err, "tags-prune");
                            invalidate();
                            return;
                        }
                        if (missing_ids.empty()) {
                            const std::wstring msg = ulp::str::concat_strings(
                                L"All ", format_count(total_count),
                                L" tagged file(s) in data\\tags.db currently exist on disk.");
                            if (!in_modal_) {
                                in_modal_ = true;
                                MessageBoxW(hwnd_, msg.c_str(), L"Prune Missing Tags", MB_ICONINFORMATION | MB_OK);
                                in_modal_ = false;
                            }
                            invalidate();
                            return;
                        }
                        if (in_modal_) {
                            invalidate();
                            return;
                        }
                        in_modal_ = true;
                        const std::wstring msg = ulp::str::concat_strings(
                            L"Remove tags for ", format_count(missing_ids.size()),
                            missing_ids.size() == 1 ? L" file" : L" files",
                            L" that no longer exist on disk?\n\nThis deletes their entries from data\\tags.db and clears their tags from the active collection if still present.");
                        const bool confirmed = confirm_box(hwnd_, L"Prune Missing Tags", msg);
                        in_modal_ = false;
                        if (!confirmed) {
                            invalidate();
                            return;
                        }
                        sh_.engine.post_when_ready([this, missing_ids = std::move(missing_ids)](Db& db) {
                            TagStore store;
                            std::string rm_err;
                            if (!store.open(tags_db_path(), &rm_err) || !store.remove_ids(missing_ids, &rm_err)) {
                                sh_.call([this, rm_err] {
                                    sh_.notify("error", "Tags", "Failed to prune tags from tags.db", rm_err, "tags-prune");
                                });
                                return;
                            }
                            const std::string coll = sh_.engine.collection();
                            if (db.ensure_collection_status(coll, 0) == Db::CollectionStatus::Ready) {
                                static constexpr std::array<std::string_view, 1> tags_field = {"t"};
                                constexpr size_t CHUNK = 1024;
                                bool updated_coll = false;
                                std::vector<uint64_t> present;
                                for (size_t i = 0; i < missing_ids.size(); i += CHUNK) {
                                    const size_t n = std::min(CHUNK, missing_ids.size() - i);
                                    const auto pts = db.retrieve(coll, std::span{missing_ids.data() + i, n}, tags_field);
                                    if (!pts || pts->points.empty()) continue;
                                    present.clear();
                                    present.reserve(pts->points.size());
                                    for (const auto& p : pts->points) {
                                        if (!p.p.t.empty()) present.push_back(p.id);
                                    }
                                    if (!present.empty() && db.set_tags(coll, present, {})) {
                                        updated_coll = true;
                                    }
                                }
                                if (updated_coll) (void)db.flush(coll);
                            }
                            sh_.call([this, count = missing_ids.size()] {
                                sh_.refresh_tags();
                                sh_.notify("info", "Tags", "Pruned missing tags",
                                    ulp::str::concat_strings("Removed tags for ", to_fixed_str(count), count == 1 ? " missing file." : " missing files."),
                                    "tags-prune");
                            });
                        });
                        invalidate();
                    });
                });
                break;
            }
            case IdClearFailed: {
                if (sh_.indexer_running) break;
                std::error_code ec;
                fs::remove(failed_path(sh_.settings.model_name), ec);
                if (ec) {
                    sh_.notify("error", "Indexer", "Failed to clear failed-files cache", ec.message(), "clear-failed");
                    break;
                }
                sh_.failed_files.clear();
                send_launcher_or_notify(Cmd::StartIndex, "start indexing");
                sh_.poll_indexer(true);
                break;
            }
            case IdOpenFailedLog:
                if (std::string open_err; !open_file(failed_path(sh_.settings.model_name).wstring(), &open_err)) {
                    sh_.notify("error", "Indexer", "Failed to open failed-files log", open_err, "open-failed-log");
                }
                break;
            case IdFailedRow:
                if (idx >= 0 && std::cmp_less(idx, sh_.failed_files.size()) && !sh_.failed_files[idx].path.empty()) {
                    if (std::string rev_err; !reveal_in_explorer(sh_.failed_files[idx].path, &rev_err)) {
                        sh_.notify("error", "Explorer", "Failed to reveal file in Explorer", rev_err, "reveal-failed");
                    }
                }
                break;
            case IdScopeAll:
                sh_.settings.whole_pc = true;
                sh_.save();
                break;
            case IdScopeCustom:
                sh_.settings.whole_pc = false;
                sh_.save();
                break;
            case IdAddInclude:
                if (auto dir = pick_path(true)) {
                    std::vector<std::wstring> existing;
                    existing.reserve(sh_.settings.include_dirs.size());
                    for (const auto& d : sh_.settings.include_dirs) existing.push_back(to_wide(d));
                    if (is_duplicate_path_rule(dir->wstring(), existing)) {
                        include_error_ = L"That folder is already included";
                        break;
                    }
                    include_error_.clear();
                    sh_.settings.include_dirs.push_back(to_utf8(dir->wstring()));
                    sh_.save();
                }
                break;
            case IdRemoveInclude:
                if (idx >= 0 && std::cmp_less(idx, sh_.settings.include_dirs.size())) {
                    sh_.settings.include_dirs.erase(sh_.settings.include_dirs.begin() + idx);
                    include_error_.clear();
                    sh_.save();
                }
                break;
            case IdToggleImages:
                sh_.settings.index_images = !sh_.settings.index_images;
                if (!sh_.settings.index_images && !sh_.settings.index_videos) sh_.settings.index_videos = true;
                sh_.save();
                break;
            case IdToggleVideos:
                sh_.settings.index_videos = !sh_.settings.index_videos;
                if (!sh_.settings.index_images && !sh_.settings.index_videos) sh_.settings.index_images = true;
                sh_.save();
                break;
            case IdMinKbStep: {
                static constexpr std::array<uint32_t, 6> steps = {0, 4, 16, 64, 256, 1024};
                uint32_t next = steps[0];
                for (size_t i = 0; i < steps.size(); ++i) {
                    if (sh_.settings.min_file_kb == steps[i]) {
                        next = steps[(i + 1) % steps.size()];
                        break;
                    }
                }
                sh_.settings.min_file_kb = next;
                sh_.save();
                break;
            }
            case IdAddExcludeFolder:
                if (auto dir = pick_path(true)) add_exclude(dir->wstring());
                break;
            case IdAddExcludePattern: add_exclude_from_field(); break;
            case IdIncludeFilterField: focus_field(include_filter_field_); break;
            case IdClearIncludeFilter: include_filter_field_.set(L""); break;
            case IdExcludeField: focus_field(exclude_field_); break;
            case IdExcludeFilterField: focus_field(exclude_filter_field_); break;
            case IdClearExcludeFilter: exclude_filter_field_.set(L""); break;
            case IdRemoveExclude:
                if (idx >= 0 && std::cmp_less(idx, sh_.settings.exclude_dirs.size())) {
                    sh_.settings.exclude_dirs.erase(sh_.settings.exclude_dirs.begin() + idx);
                    sh_.save();
                }
                break;
            case IdToggleHotkey:
                sh_.settings.hotkey_enabled = !sh_.settings.hotkey_enabled;
                sh_.save();
                reload_launcher_hotkey();
                update_switch_anims();
                break;
            case IdRecordHotkey:
                if (recording_hotkey_) {
                    stop_recording();
                } else {
                    recording_hotkey_ = true;
                    send_cmd_value(find_launcher(), Cmd::SuspendHotkey, uint32_t{1});
                }
                break;
            case IdResetHotkey:
                sh_.settings.hotkey_mods = MOD_ALT;
                sh_.settings.hotkey_vk = VK_SPACE;
                sh_.settings.hotkey_enabled = true;
                sh_.save();
                reload_launcher_hotkey();
                update_switch_anims();
                break;
            case IdToggleStartup: {
                const bool want = !startup_enabled_;
                if (!set_startup_enabled(want)) {
                    sh_.notify("error", "Settings", "Failed to update Windows startup setting", win32_error_utf8(), "startup-reg");
                }
                startup_enabled_ = is_startup_enabled();
                update_switch_anims();
                break;
            }
            case IdToggleHideFocus:
                sh_.settings.hide_on_focus_loss = !sh_.settings.hide_on_focus_loss;
                sh_.save();
                update_switch_anims();
                break;
            case IdToggleHwAccel:
                sh_.settings.hardware_acceleration = !sh_.settings.hardware_acceleration;
                sh_.save();
                (void)sh_.gfx.set_hardware_acceleration(sh_.settings.hardware_acceleration, hwnd_);
                if (sh_.gfx.is_warp() && sh_.settings.hardware_acceleration) {
                    sh_.notify("warning", "Graphics", "Hardware GPU rendering unavailable",
                               "Direct3D fell back to WARP software rendering; animations and video playback may be slower.", "warp-fallback");
                } else {
                    sh_.clear_notification_key("Graphics", "warp-fallback");
                }
                sh_.refresh_theme(false, false);
                update_switch_anims();
                if (sh_.redraw_all) sh_.redraw_all();
                break;
            case IdToggleAutoUpdate:
                sh_.settings.auto_check_updates = !sh_.settings.auto_check_updates;
                sh_.save();
                update_switch_anims();
                break;
            case IdCheckUpdates:
                start_update_check(true);
                break;
            case IdInstallUpdate:
                start_update_install();
                break;
            case IdOpenReleaseUrl: {
                const std::wstring url = sh_.update_state.release_url.empty()
                    ? std::wstring{GITHUB_RELEASES_PAGE_URL}
                    : to_wide(sh_.update_state.release_url);
                std::string err;
                if (!open_file(url, &err)) {
                    sh_.notify("warning", "Updates", "Could not open releases page", err, "open-release-url");
                }
                break;
            }
            case IdThumbFit:
                sh_.settings.thumb_fit = idx == static_cast<int>(ThumbFit::Contain) ? "contain" : "crop";
                sh_.save();
                if (sh_.redraw_all) sh_.redraw_all();
                break;
            case IdThumbDblClick:
                sh_.settings.thumb_dblclick = idx == static_cast<int>(ThumbDblClick::Preview) ? "preview" : "open";
                sh_.save();
                if (sh_.redraw_all) sh_.redraw_all();
                break;
            case IdPreviewWheelZoom:
                sh_.settings.preview_wheel_zoom = (idx == 1);
                sh_.save();
                if (sh_.redraw_all) sh_.redraw_all();
                break;
            case IdDupThresholdSlider:
                dragging_dup_slider_ = true;
                SetCapture(hwnd_);
                update_dup_threshold_from_x(p.x);
                break;
            case IdThemeChip: {
                const auto& entries = sh_.themes.entries();
                if (idx >= 0 && static_cast<size_t>(idx) < entries.size()) {
                    if (entries[static_cast<size_t>(idx)].is_liquid_glass && !sh_.liquid_glass_allowed()) break;
                    sh_.theme_spec_override.reset();
                    sh_.theme_override.reset();
                    sh_.settings.theme = entries[static_cast<size_t>(idx)].id;
                    sh_.refresh_theme(false, false);
                    sh_.save();
                }
                break;
            }
            case IdNewTheme:
                if (open_theme_editor) open_theme_editor(nullptr, false);
                break;
            case IdDuplicateTheme:
                if (open_theme_editor) open_theme_editor(sh_.themes.find(sh_.theme.id), false);
                break;
            case IdEditTheme:
                if (const ThemeEntry* cur = sh_.themes.find(sh_.theme.id);
                    cur && cur->custom && !is_example_theme_entry(*cur) && open_theme_editor) {
                    open_theme_editor(cur, true);
                }
                break;
            case IdOpenThemesDir: {
                ensure_themes_dir();
                std::string err;
                if (!open_file(themes_dir().wstring(), &err)) {
                    sh_.notify("warning", "Themes", "Could not open themes folder", err, "open-themes-dir");
                }
                break;
            }
            case IdReloadThemes:
                sh_.theme_spec_override.reset();
                sh_.refresh_theme(true, true);
                break;
            case IdIdleStep: {
                static constexpr std::array<int32_t, 6> steps = {0, 60, 180, 600, 1800, -1};
                int32_t next = 0;
                for (size_t i = 0; i < steps.size(); ++i) {
                    if (sh_.settings.ui_idle_timeout_s == steps[i]) {
                        next = steps[(i + 1) % steps.size()];
                        break;
                    }
                }
                sh_.settings.ui_idle_timeout_s = next;
                sh_.save();
                break;
            }
            case IdBrowseModelDir:
                if (auto dir = pick_path(true)) {
                    sh_.settings.model_dir = to_utf8(dir->wstring());
                    scan_models();
                    sh_.save();
                    if (sh_.settings_changed) sh_.settings_changed();
                }
                break;
            case IdModelChip:
                if (idx >= 0 && std::cmp_less(idx, models_.size())) {
                    confirm_and_set_model(models_[idx]);
                }
                break;
            case IdUseBuiltinModel:
                if (idx >= 0 && std::cmp_less(idx, BUILTIN_MODELS.size())) {
                    confirm_and_set_model(std::string{BUILTIN_MODELS[idx].name});
                }
                break;
            case IdDownloadBuiltinModel:
                if (idx >= 0 && std::cmp_less(idx, BUILTIN_MODELS.size())) {
                    const BuiltinModel& b = BUILTIN_MODELS[idx];
                    if (model_job_.busy) {
                        if (model_job_target_ == b.name) model_job_.thread.request_stop();
                    } else {
                        start_model_download_for(std::string{b.repo}, std::string{b.name});
                    }
                }
                break;
            case IdRefreshModels:
                scan_models();
                break;
            case IdUseDownloadedModel:
                if (idx >= 0 && std::cmp_less(idx, downloaded_models_.size())) {
                    confirm_and_set_model(downloaded_models_[idx].name);
                }
                break;
            case IdDeleteModel: {
                if (idx < 0 || std::cmp_greater_equal(idx, downloaded_models_.size())) break;
                const ModelStorageInfo m = downloaded_models_[idx];
                const bool is_active = m.name == sh_.settings.model_name;
                if (is_active && sh_.indexer_running) break;
                const std::wstring msg = concat_wide(
                    L"Delete downloaded model files for '", m.name, L"' (",
                    format_size(m.bytes),
                    L")?\n\nYour indexed Qdrant database collections and tags will not be touched.");
                if (!in_modal_) {
                    in_modal_ = true;
                    const bool confirmed = confirm_box(hwnd_, L"Delete Model Files", msg);
                    in_modal_ = false;
                    if (confirmed) {
                        std::string del_err;
                        const fs::path dir = to_wide(sh_.settings.model_dir);
                        if (!delete_downloaded_model(dir, m.name, &del_err)) {
                            sh_.notify("error", "Model", ulp::str::concat_strings("Failed to delete model files for '", m.name, "'"), del_err, "model-delete");
                        }
                        scan_models();
                        if (is_active) {
                            sh_.engine.encoder().load_async(dir, sh_.settings.model_name);
                        }
                    }
                }
                break;
            }
            case IdModelField: focus_field(model_field_); break;
            case IdRepoField: focus_field(repo_field_); break;
            case IdDownloadModel:
                commit_fields();
                start_model_download();
                break;
            case IdDeviceAuto:
                sh_.settings.device = "auto";
                sh_.save();
                break;
            case IdDeviceCpu:
                sh_.settings.device = "cpu";
                sh_.save();
                break;
            case IdBatchPreset:
                sh_.settings.batch_size = static_cast<uint32_t>(idx);
                batch_field_.set(idx > 0 ? to_fixed_wstr(idx).str() : std::wstring{});
                sh_.save();
                break;
            case IdBatchField: focus_field(batch_field_); break;
            case IdStaleNotifyField: focus_field(stale_notify_field_); break;
            case IdStaleRepeatField: focus_field(stale_repeat_field_); break;
            case IdResetAutoBatch: {
                // Re-read first: the indexer owns the rest of this file and may have written to it since
                IndexState updated;
                const bool saved = update_index_state(sh_.settings.model_name, [&](IndexState& st) {
                    st.auto_batch = 0;
                    st.auto_batch_key.clear();
                    updated = st;
                });
                if (!saved) {
                    sh_.notify("warning", "Settings", "Failed to save state.json", win32_error_utf8(), "save-state");
                }
                sh_.index_state = std::move(updated);
                break;
            }
            case IdBrowseScript:
                if (auto f = pick_path(false, L"Python Script", L"*.py")) {
                    sh_.settings.vision_script = to_utf8(f->wstring());
                    sh_.save();
                }
                break;
            case IdClearScript:
                sh_.settings.vision_script.clear();
                sh_.save();
                break;
            case IdBrowseVenv:
                if (auto dir = pick_path(true)) {
                    sh_.settings.venv_dir = to_utf8(dir->wstring());
                    sh_.save();
                    probe_venv();
                }
                break;
            case IdBackendChip: {
                static constexpr std::array<const char*, 4> b = {"rocm", "cuda", "cpu", "manual"};
                sh_.settings.torch_backend = b[static_cast<size_t>(std::clamp(idx, 0, 3))];
                sh_.save();
                break;
            }
            case IdGpuDtypeChip: {
                static constexpr std::array<const char*, 4> d = {"auto", "float16", "bfloat16", "float32"};
                sh_.settings.gpu_dtype = d[static_cast<size_t>(std::clamp(idx, 0, 3))];
                sh_.save();
                break;
            }
            case IdArchField: focus_field(arch_field_); break;
            case IdCudaPreset:
                sh_.settings.cuda_version = std::string{cuda_versions[static_cast<size_t>(std::clamp(idx, 0, static_cast<int>(cuda_versions.size()) - 1))]};
                cuda_field_.set(to_wide(sh_.settings.cuda_version));
                sh_.save();
                break;
            case IdCudaField: focus_field(cuda_field_); break;
            case IdTorchField: focus_field(torch_field_); break;
            case IdPyVerField: focus_field(py_ver_field_); break;
            case IdPyVerChip: {
                static constexpr std::array<const char*, 4> v = {"3.14", "3.13", "3.12", "3.11"};
                sh_.settings.python_version = v[static_cast<size_t>(std::clamp(idx, 0, 3))];
                py_ver_field_.set(to_wide(sh_.settings.python_version));
                sh_.save();
                break;
            }
            case IdDownloadNugetPy:
                commit_fields();
                run_venv_task([this, in = venv_job_inputs()](const std::stop_token& stop) { download_portable_python(in, stop); });
                return;
            case IdOpenTerminal: open_venv_terminal(); break;
            case IdUpdateVenv:
                run_venv_task([this, in = venv_job_inputs()](const std::stop_token&) { install_packages_in_worker(in); });
                return;
            case IdRecreateVenv: {
                if (in_modal_) break;
                std::wstring msg = concat_wide(
                    L"Recreate Python environment at:\n", sh_.settings.venv_dir,
                    L"\n\nExisting files and packages in this folder will be deleted and reinstalled.");
                if (sh_.indexer_running) {
                    msg += L"\n\nWarning: Indexing is currently running and may fail or abort if its Python environment is replaced.";
                }
                in_modal_ = true;
                const bool confirmed = confirm_box(hwnd_, L"Recreate Python Environment", msg);
                in_modal_ = false;
                if (!confirmed) break;
                if (venv_.portable) {
                    // Portable interpreters are not venvs: re-download the selected version instead
                    run_venv_task([this, in = venv_job_inputs()](const std::stop_token& stop) {
                        std::error_code ec;
                        fs::remove_all(to_wide(in.venv_dir), ec);
                        if (ec) {
                            const std::wstring err = concat_wide(L"Failed to remove existing environment: ", ec.message());
                            report(venv_job_, err, true);
                            notify_async("error", "Venv", "Failed to remove Python environment", to_utf8(err), "venv-setup");
                            return;
                        }
                        download_portable_python(in, stop);
                    });
                    return;
                }
                run_venv_task([this, in = venv_job_inputs()](const std::stop_token&) {
                    const fs::path vdir = to_wide(in.venv_dir);
                    std::error_code ec;
                    if (fs::exists(vdir, ec)) {
                        append_venv_log(L"Removing old environment…");
                        fs::remove_all(vdir, ec);
                        if (ec) {
                            const std::wstring err = concat_wide(L"Failed to remove existing environment: ", ec.message());
                            report(venv_job_, err, true);
                            notify_async("error", "Venv", "Failed to remove Python environment", to_utf8(err), "venv-setup");
                            return;
                        }
                    }
                    const std::wstring vdir_w = vdir.wstring();
                    if (!exec_logged(in.base_python, make_array<std::wstring_view>(L"-m", L"venv", vdir_w))) {
                        notify_async("error", "Venv", "Failed to create Python venv",
                                     ulp::str::concat_strings("Could not create virtual environment at '", in.venv_dir, "'."), "venv-setup");
                        return;
                    }
                    install_packages_in_worker(in);
                });
                return;
            }
            case IdDeleteVenv: {
                if (in_modal_) break;
                std::wstring msg = concat_wide(
                    L"Delete Python environment at:\n", sh_.settings.venv_dir,
                    L"\n\nYou will need to recreate it before indexing or exporting text models.");
                if (sh_.indexer_running) {
                    msg += L"\n\nWarning: Indexing is currently running and uses this environment.";
                }
                in_modal_ = true;
                const bool confirmed = confirm_box(hwnd_, L"Delete Python Environment", msg);
                in_modal_ = false;
                if (!confirmed) break;
                run_venv_task([this, in = venv_job_inputs()](const std::stop_token&) {
                    const fs::path vdir = to_wide(in.venv_dir);
                    std::error_code ec;
                    fs::remove_all(vdir, ec);
                    if (ec) {
                        const std::wstring err = concat_wide(L"Failed to delete environment: ", ec.message());
                        report(venv_job_, err, true);
                        notify_async("error", "Venv", "Failed to delete Python environment", to_utf8(err), "venv-setup");
                        return;
                    }
                    append_venv_log(L"Virtual environment deleted.");
                });
                return;
            }
            case IdScrollbar:
                direct_manip_.stop();
                if (contains(scroll_thumb_, p)) {
                    dragging_scroll_ = true;
                    drag_y_ = p.y;
                    drag_scroll_start_ = scroll_;
                    SetCapture(hwnd_);
                }
                break;
            default: break;
        }
        invalidate();
    }

    void on_key(UINT vk) {
        if (recording_hotkey_) {
            if (vk == VK_ESCAPE) {
                stop_recording();
                invalidate();
                return;
            }
            if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || vk == VK_LWIN || vk == VK_RWIN) return;
            uint32_t mods = 0;
            if (GetKeyState(VK_CONTROL) < 0) mods |= MOD_CONTROL;
            if (GetKeyState(VK_MENU) < 0) mods |= MOD_ALT;
            if (GetKeyState(VK_SHIFT) < 0) mods |= MOD_SHIFT;
            if (GetKeyState(VK_LWIN) < 0 || GetKeyState(VK_RWIN) < 0) mods |= MOD_WIN;
            if (mods == 0) mods = MOD_ALT;
            sh_.settings.hotkey_mods = mods;
            sh_.settings.hotkey_vk = vk;
            sh_.settings.hotkey_enabled = true;
            sh_.save();
            stop_recording();
            reload_launcher_hotkey();
            invalidate();
            return;
        }
        if (active_field_) {
            if (vk == VK_RETURN) {
                if (active_field_ == &exclude_field_) {
                    add_exclude_from_field();
                } else if (active_field_ != &include_filter_field_ && active_field_ != &exclude_filter_field_) {
                    commit_fields();
                }
                active_field_->focused = false;
                active_field_ = nullptr;
                sync_caret_timer(false);
                invalidate();
                return;
            }
            if (vk == VK_ESCAPE) {
                if (active_field_ == &include_filter_field_ || active_field_ == &exclude_filter_field_) {
                    active_field_->set(L"");
                } else {
                    sync_fields();
                }
                active_field_->focused = false;
                active_field_ = nullptr;
                sync_caret_timer(false);
                invalidate();
                return;
            }
            bool handled = false;
            active_field_->on_key(hwnd_, vk, handled);
            sync_caret_timer();
            invalidate();
            return;
        }
        if (vk == VK_ESCAPE) hide();
    }

    void on_char(wchar_t c) {
        if (!active_field_ || recording_hotkey_) return;
        if ((active_field_ == &batch_field_ || active_field_ == &stale_notify_field_ || active_field_ == &stale_repeat_field_) && (c < L'0' || c > L'9')) return;
        if (active_field_->on_char(c)) {
            sync_caret_timer();
            invalidate();
        }
    }

    [[nodiscard]] bool minimized() const noexcept { return hwnd_ != nullptr && IsIconic(hwnd_) != FALSE; }
    [[nodiscard]] bool live_visible() const noexcept { return window_can_render_live(visible(), minimized()); }

    void release_capture_if_owned() noexcept {
        if (hwnd_ && GetCapture() == hwnd_) ReleaseCapture();
    }

    void clear_active_field() noexcept {
        if (active_field_) {
            active_field_->focused = false;
            active_field_->caret_on = false;
            active_field_ = nullptr;
        }
        sync_caret_timer(false);
    }

    void set_glass_timer(bool active, bool force_refresh = false) noexcept {
        if (!hwnd_) {
            glass_timer_active_ = false;
            return;
        }
        if (active) {
            if (!glass_timer_active_ || force_refresh) {
                SetTimer(hwnd_, TIMER_GLASS, usylibpp::ui::refresh_timer_interval_ms(hwnd_), nullptr);
                glass_timer_active_ = true;
            }
        } else if (glass_timer_active_) {
            KillTimer(hwnd_, TIMER_GLASS);
            glass_timer_active_ = false;
        }
    }

    void sync_glass_timer(bool force_refresh = false) noexcept {
        if (!hwnd_) {
            glass_timer_active_ = false;
            return;
        }
        if (!live_visible() || !glass_active() || sh_.test_mode || sh_.display_suspended) {
            set_glass_timer(false);
            glass_.clear_vsync_burst();
            return;
        }
        if (!modal_sizemove_ && glass_.wants_vsync_burst()) {
            set_glass_timer(false);
            if (!anim_active_) start_anim();
            return;
        }
        set_glass_timer(true, force_refresh);
    }

    void sync_live_timers() noexcept {
        if (!hwnd_) return;
        const bool live = live_visible();
        if (live) {
            SetTimer(hwnd_, TIMER_POLL, 500, nullptr);
        } else {
            KillTimer(hwnd_, TIMER_POLL);
        }
        sync_glass_timer(true);
    }

    void sync_caret_timer(bool reset_on = true) noexcept {
        const auto blink_ms = caret_blink_interval_ms(GetCaretBlinkTime());
        const CaretDecision d = caret_timer_decision(visible(), minimized(), false, window_active_, active_field_ != nullptr, blink_ms);
        if (!d.visible) {
            if (hwnd_) KillTimer(hwnd_, TIMER_CARET);
            if (active_field_) active_field_->caret_on = false;
            return;
        }
        if (reset_on || !d.run_timer) active_field_->caret_on = true;
        if (hwnd_) {
            if (d.run_timer && blink_ms) {
                SetTimer(hwnd_, TIMER_CARET, *blink_ms, nullptr);
            } else {
                KillTimer(hwnd_, TIMER_CARET);
            }
        }
    }

    // ------------------------------------------------------------------------------------------
    // Window procedure
    // ------------------------------------------------------------------------------------------

    bool ensure_hwnd() {
        if (hwnd_) return true;
        const DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
        const auto initial_size = [style](UINT dpi) noexcept {
            const float s = (dpi > 0 ? static_cast<float>(dpi) : 96.0f) / 96.0f;
            RECT rc{.left = 0, .top = 0, .right = static_cast<LONG>(920 * s), .bottom = static_cast<LONG>(720 * s)};
            AdjustWindowRectExForDpi(&rc, style, FALSE, 0, dpi);
            return SIZE{.cx = rc.right - rc.left, .cy = rc.bottom - rc.top};
        };
        const UINT sys_dpi = GetDpiForSystem();
        const SIZE guess = initial_size(sys_dpi);

        hwnd_ = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, SETTINGS_CLASS, L"usyseek — Settings & Indexing",
                                style, CW_USEDEFAULT, CW_USEDEFAULT, guess.cx, guess.cy,
                                nullptr, nullptr, inst_, this);
        if (!hwnd_) return false;
        if (saved_placement_) {
            WINDOWPLACEMENT wp = *saved_placement_;
            wp.showCmd = SW_HIDE;
            SetWindowPlacement(hwnd_, &wp);
            ensure_window_on_screen(hwnd_);
        } else {
            if (const UINT dpi = GetDpiForWindow(hwnd_); dpi != 0 && dpi != sys_dpi) {
                // The window can land on a monitor whose scale differs from the (sign-in time) system DPI.
                SIZE sz = initial_size(dpi);
                MONITORINFO mi{.cbSize = sizeof(mi)};
                if (GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &mi)) {
                    sz.cx = std::min<LONG>(sz.cx, std::max<LONG>(1, mi.rcWork.right - mi.rcWork.left));
                    sz.cy = std::min<LONG>(sz.cy, std::max<LONG>(1, mi.rcWork.bottom - mi.rcWork.top));
                }
                SetWindowPos(hwnd_, nullptr, 0, 0, sz.cx, sz.cy, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
            ensure_window_on_screen(hwnd_, 40.0f, 160.0f, 24.0f, true);
        }
        icons_.apply(hwnd_, inst_, 101);
        if (!target_.attach(sh_.gfx, hwnd_, glass_active())) {
            DestroyWindow(hwnd_);
            return false;
        }
        direct_manip_.set_on_activity([this] { start_anim(); });
        direct_manip_.init(hwnd_, {.pan_x = false, .pan_y = true, .inertia = true});
        atomic_hwnd_.store(hwnd_, std::memory_order_release);
        return true;
    }

    static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* self = static_cast<SettingsWindow*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            self->hwnd_ = hwnd;
            self->atomic_hwnd_.store(hwnd, std::memory_order_release);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (msg == WM_NCDESTROY) {
            if (auto* self = reinterpret_cast<SettingsWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA))) {
                self->atomic_hwnd_.store(nullptr, std::memory_order_release);
                self->hwnd_ = nullptr;
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
        if (auto* self = reinterpret_cast<SettingsWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA))) {
            return self->handle(msg, wp, lp);
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp) {
        const auto to_dip = [this](LPARAM l) -> D2D1_POINT_2F {
            const float s = target_.scale();
            return {.x = GET_X_LPARAM(l) / s, .y = GET_Y_LPARAM(l) / s};
        };
        switch (msg) {
            case WM_ERASEBKGND: return 1;
            case WM_PAINT: {
                PAINTSTRUCT ps;
                BeginPaint(hwnd_, &ps);
                if (live_visible() || sh_.test_mode) (void)render();
                EndPaint(hwnd_, &ps);
                return 0;
            }
            case WM_WINDOWPOSCHANGING: {
                if (glass_active() && visible() && in_sizemove_) {
                    const auto* wpos = reinterpret_cast<const WINDOWPOS*>(lp);
                    if (wpos) {
                        RECT win_rc{};
                        GetWindowRect(hwnd_, &win_rc);
                        const bool size_same = (wpos->flags & SWP_NOSIZE) ||
                            (wpos->cx == (win_rc.right - win_rc.left) && wpos->cy == (win_rc.bottom - win_rc.top));
                        resize_pending_ = !size_same;
                        if (size_same && !(wpos->flags & SWP_NOMOVE)) {
                            POINT cur_origin{.x = 0, .y = 0};
                            ClientToScreen(hwnd_, &cur_origin);
                            const POINT next_origin{
                                .x = wpos->x + (cur_origin.x - win_rc.left),
                                .y = wpos->y + (cur_origin.y - win_rc.top),
                            };
                            if (!rendering_ &&
                                (next_origin.x != glass_.last_rendered_origin().x ||
                                 next_origin.y != glass_.last_rendered_origin().y)) {
                                glass_.set_origin_override(next_origin);
                                const auto clear_override = wil::scope_exit([&] { glass_.set_origin_override(std::nullopt); });
                                full_dirty_ = true;
                                render();
                                if (visible() && !anim_active_) ValidateRect(hwnd_, nullptr);
                            }
                        }
                    }
                }
                break;
            }
            case WM_SIZE:
                resize_pending_ = false;
                if (wp == SIZE_MINIMIZED) {
                    snap_anims();
                    anim_active_ = false;
                    tooltip_.clear(hwnd_, TIMER_TOOLTIP, false);
                    sync_caret_timer(false);
                    sync_live_timers();
                } else {
                    sync_live_timers();
                    target_.resize(LOWORD(lp), HIWORD(lp));
                    direct_manip_.resize(LOWORD(lp), HIWORD(lp));
                    scroll_ = target_scroll_ = std::clamp(scroll_, 0.0f, max_scroll());
                    full_dirty_ = true;
                    render();
                    if (glass_active() && visible() && !anim_active_) ValidateRect(hwnd_, nullptr);
                }
                return 0;
            case WM_MOVE:
                if (glass_active() && visible()) {
                    if (in_sizemove_ && resize_pending_) return 0;
                    POINT cur_origin{.x = 0, .y = 0};
                    ClientToScreen(hwnd_, &cur_origin);
                    if (cur_origin.x != glass_.last_rendered_origin().x ||
                        cur_origin.y != glass_.last_rendered_origin().y) {
                        full_dirty_ = true;
                        if (in_sizemove_) {
                            render();
                        } else {
                            invalidate();
                        }
                    }
                }
                return 0;
            case WM_ENTERSIZEMOVE:
                in_sizemove_ = true;
                resize_pending_ = false;
                if (sh_.on_modal_sizemove) sh_.on_modal_sizemove(true);
                if (glass_active()) glass_.set_sizemove(true, sh_.desktop_dupl, sh_.gfx);
                return 0;
            case WM_EXITSIZEMOVE:
                in_sizemove_ = false;
                resize_pending_ = false;
                if (sh_.on_modal_sizemove) sh_.on_modal_sizemove(false);
                glass_.set_sizemove(false, sh_.desktop_dupl, sh_.gfx); // unconditional: always balance the freeze
                ensure_window_on_screen(hwnd_);
                if (glass_active()) {
                    if (sh_.gfx.adapter_stale(hwnd_)) recover();
                    sync_live_timers();
                    (void)poll_status();
                    full_dirty_ = true;
                    render();
                    if (visible() && !anim_active_) ValidateRect(hwnd_, nullptr);
                } else {
                    if (sh_.gfx.adapter_stale(hwnd_)) recover();
                    full_dirty_ = true;
                    render();
                }
                return 0;
            case WM_DISPLAYCHANGE:
                sh_.desktop_dupl.reset();
                glass_.invalidate_backdrop();
                if (visible()) {
                    ensure_window_on_screen(hwnd_);
                    if (sh_.gfx.adapter_stale(hwnd_)) {
                        recover();
                    } else {
                        (void)target_.sync_hdr(true);
                    }
                    sync_live_timers();
                    invalidate();
                } else if (sh_.gfx.adapter_stale(hwnd_)) {
                    target_.release();
                    glass_.release();
                    full_dirty_ = true;
                }
                return 0;
            case WM_THEMECHANGED:
                if (sh_.refresh_system_prefs() && visible()) {
                    invalidate();
                }
                return 0;
            case WM_SETTINGCHANGE:
                if (usylibpp::ui::is_workarea_change(wp) && visible()) {
                    ensure_window_on_screen(hwnd_);
                }
                if (usylibpp::ui::is_caret_blink_change(wp)) {
                    sync_caret_timer();
                }
                if (usylibpp::ui::is_immersive_color_change(lp)) {
                    sh_.on_windows_theme_changed();
                }
                if (sh_.refresh_system_prefs() && visible()) {
                    invalidate();
                }
                return 0;
            case WM_DWMCOLORIZATIONCOLORCHANGED:
                sh_.on_windows_theme_changed();
                return 0;
            case WM_DPICHANGED: {
                full_dirty_ = true;
                icons_.apply(hwnd_, inst_, 101);
                const RECT* r = reinterpret_cast<const RECT*>(lp);
                SetWindowPos(hwnd_, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
                target_.sync_dpi();
                return 0;
            }
            case WM_GETMINMAXINFO: {
                auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
                const float s = static_cast<float>(GetDpiForWindow(hwnd_)) / 96.0f;
                mmi->ptMinTrackSize = {.x = static_cast<LONG>(420 * s), .y = static_cast<LONG>(520 * s)};
                return 0;
            }
            case WM_ACTIVATE: {
                const bool active = wm_activate_is_active(LOWORD(wp), HIWORD(wp) != 0);
                if (window_active_ != active) {
                    window_active_ = active;
                    bool startup_changed = false;
                    if (active) {
                        startup_changed = refresh_startup_state();
                        if (startup_changed) update_switch_anims();
                    } else {
                        tooltip_.clear(hwnd_, TIMER_TOOLTIP, false);
                        if (recording_hotkey_) {
                            stop_recording();
                            if (visible()) invalidate();
                        }
                    }
                    sync_caret_timer();
                    if ((active_field_ || startup_changed) && visible()) invalidate();
                }
                break;
            }
            case WM_SETCURSOR:
                if (LOWORD(lp) == HTCLIENT) {
                    POINT pt;
                    GetCursorPos(&pt);
                    ScreenToClient(hwnd_, &pt);
                    const Hit* h = hit_test(hits_, {.x = static_cast<float>(pt.x) / target_.scale(), .y = static_cast<float>(pt.y) / target_.scale()});
                    const int id = h ? h->id : 0;
                    const bool ibeam = is_text_field_id(id);
                    SetCursor(ibeam ? cursor_ibeam_ : (id && id != IdLockedExclude ? cursor_hand_ : cursor_arrow_));
                    return TRUE;
                }
                break;
            case WM_MOUSEMOVE: {
                if (!tracking_) {
                    TRACKMOUSEEVENT tme{.cbSize = sizeof(tme), .dwFlags = TME_LEAVE, .hwndTrack = hwnd_, .dwHoverTime = 0};
                    TrackMouseEvent(&tme);
                    tracking_ = true;
                }
                const D2D1_POINT_2F p = to_dip(lp);
                if (dragging_dup_slider_) {
                    if ((static_cast<uint16_t>(GetAsyncKeyState(VK_LBUTTON)) & 0x8000u) == 0u) {
                        finish_dup_slider_drag();
                    } else {
                        update_dup_threshold_from_x(p.x);
                        return 0;
                    }
                }
                if (dragging_scroll_) {
                    if ((static_cast<uint16_t>(GetAsyncKeyState(VK_LBUTTON)) & 0x8000u) == 0u) {
                        dragging_scroll_ = false;
                        release_capture_if_owned();
                    } else {
                        const float track = view_height() - 8.0f - height(scroll_thumb_);
                        if (track > 0.0f) {
                            scroll_ = target_scroll_ = std::clamp(drag_scroll_start_ + ((p.y - drag_y_) / track * max_scroll()), 0.0f, max_scroll());
                        }
                        invalidate();
                        return 0;
                    }
                }
                if (hits_.empty()) flush();
                const Hit* h = hit_test(hits_, p);
                const int id = h ? h->id : IdNone;
                const int idx = h ? h->index : 0;
                if (id != raw_hover_id_ || idx != raw_hover_index_) {
                    raw_hover_id_ = id;
                    raw_hover_index_ = idx;
                    const bool animate = visible() && !sh_.test_mode;
                    const auto [vid, vidx] = visual_hover(id, idx);
                    if (vid != hover_.id || vidx != hover_.index) {
                        queue_hover_dirty(hover_.id, hover_.index);
                        queue_hover_dirty(hover_.prev_id, hover_.prev_index);
                        queue_hover_dirty(vid, vidx);
                    }
                    const bool vis_changed = hover_.set(vid, vidx, animate);
                    const wchar_t* tip = tooltip_text(id);
                    bool tip_changed = false;
                    if (tooltip_.on_hover_changed(hwnd_, TIMER_TOOLTIP, h ? &h->r : nullptr, tip != nullptr, animate)) {
                        const bool allow_now = live_visible() && window_active_ && id != IdNone && tip != nullptr;
                        tip_changed = tooltip_.show_now(allow_now, tip ? tip : L"", {}, animate);
                    }
                    const bool tip_fading = animate && tooltip_.alpha.active();
                    if ((vis_changed && animate) || tip_fading) {
                        start_anim();
                    } else if (vis_changed) {
                        invalidate();
                    } else if (tip_changed) {
                        dirty_ = true;
                        if (live_visible()) InvalidateRect(hwnd_, nullptr, FALSE);
                    }
                }
                return 0;
            }
            case WM_MOUSELEAVE: {
                tracking_ = false;
                const bool animate = visible() && !sh_.test_mode;
                tooltip_.clear(hwnd_, TIMER_TOOLTIP, animate);
                if (raw_hover_id_ != IdNone || hover_.id != IdNone) {
                    queue_hover_dirty(hover_.id, hover_.index);
                    queue_hover_dirty(hover_.prev_id, hover_.prev_index);
                    raw_hover_id_ = IdNone;
                    raw_hover_index_ = 0;
                    hover_.set(IdNone, 0, animate);
                    if (animate) {
                        start_anim();
                    } else {
                        invalidate();
                    }
                } else if (animate && tooltip_.alpha.active()) {
                    start_anim();
                }
                return 0;
            }
            case WM_LBUTTONDOWN:
                if (last_tooltip_dirty_ && tooltip_.alpha.value > 0.008f) {
                    pending_dirty_.push_back(*last_tooltip_dirty_);
                    if (visible()) InvalidateRect(hwnd_, nullptr, FALSE);
                }
                tooltip_.clear(hwnd_, TIMER_TOOLTIP);
                on_lbutton_down(to_dip(lp), false);
                return 0;
            case WM_LBUTTONDBLCLK:
                if (last_tooltip_dirty_ && tooltip_.alpha.value > 0.008f) {
                    pending_dirty_.push_back(*last_tooltip_dirty_);
                    if (visible()) InvalidateRect(hwnd_, nullptr, FALSE);
                }
                tooltip_.clear(hwnd_, TIMER_TOOLTIP);
                on_lbutton_down(to_dip(lp), true);
                return 0;
            case WM_LBUTTONUP:
                if (dragging_dup_slider_) finish_dup_slider_drag();
                dragging_scroll_ = false;
                release_capture_if_owned();
                return 0;
            case WM_CAPTURECHANGED:
                if (dragging_dup_slider_) finish_dup_slider_drag();
                dragging_scroll_ = false;
                return 0;
            case DM_POINTERHITTEST:
                if (direct_manip_.on_pointer_hit_test(wp, [this](POINT pt) {
                        const float s = target_.scale();
                        const D2D1_POINT_2F dip{.x = static_cast<float>(pt.x) / s, .y = static_cast<float>(pt.y) / s};
                        return max_scroll() > 0.0f && contains(view_rect_, dip);
                    })) {
                    tooltip_.clear(hwnd_, TIMER_TOOLTIP);
                    if (last_tooltip_dirty_) pending_dirty_.push_back(*last_tooltip_dirty_);
                    return 0;
                }
                break;
            case WM_MOUSEWHEEL: {
                POINT pt{};
                if (!wheel_client_point(hwnd_, lp, pt)) return 0;
                const float s = target_.scale();
                const D2D1_POINT_2F p{.x = static_cast<float>(pt.x) / s, .y = static_cast<float>(pt.y) / s};
                if (!contains(view_rect_, p) || max_scroll() <= 0.0f) return 0;
                tooltip_.clear(hwnd_, TIMER_TOOLTIP);
                if (last_tooltip_dirty_) pending_dirty_.push_back(*last_tooltip_dirty_);
                direct_manip_.stop();
                const int raw = GET_WHEEL_DELTA_WPARAM(wp);
                const float step = static_cast<float>(raw) * 0.9f;
                if (std::abs(raw) < WHEEL_DELTA) {
                    scroll_ = target_scroll_ = std::clamp(scroll_ - step, 0.0f, max_scroll());
                    invalidate();
                } else {
                    target_scroll_ = std::clamp(target_scroll_ - step, 0.0f, max_scroll());
                    start_anim();
                }
                return 0;
            }
            case WM_KEYDOWN:
            case WM_SYSKEYDOWN:
                if (last_tooltip_dirty_ && tooltip_.alpha.value > 0.008f) {
                    pending_dirty_.push_back(*last_tooltip_dirty_);
                    if (visible()) InvalidateRect(hwnd_, nullptr, FALSE);
                }
                tooltip_.clear(hwnd_, TIMER_TOOLTIP);
                if (msg == WM_SYSKEYDOWN && wp == VK_F4 && !recording_hotkey_) break;
                on_key(static_cast<UINT>(wp));
                return 0;
            case WM_CHAR: on_char(static_cast<wchar_t>(wp)); return 0;
            case WM_TIMER:
                switch (wp) {
                    case TIMER_CARET:
                        if (!live_visible() || !window_active_ || !active_field_) {
                            sync_caret_timer(false);
                            return 0;
                        }
                        if (glass_active() && in_sizemove_) return 0;
                        active_field_->caret_on = !active_field_->caret_on;
                        invalidate();
                        return 0;
                    case TIMER_POLL:
                        if (!live_visible()) {
                            KillTimer(hwnd_, TIMER_POLL);
                            return 0;
                        }
                        if (!(glass_active() && in_sizemove_) && poll_status()) invalidate();
                        return 0;
                    case TIMER_DEVICE:
                        KillTimer(hwnd_, TIMER_DEVICE);
                        full_dirty_ = true;
                        render();
                        return 0;
                    case TIMER_TOOLTIP: {
                        if (!live_visible() || !window_active_) {
                            tooltip_.clear(hwnd_, TIMER_TOOLTIP, false);
                            return 0;
                        }
                        const wchar_t* tip = tooltip_text(raw_hover_id_);
                        const bool animate = live_visible() && !sh_.test_mode;
                        if (tooltip_.on_timer(hwnd_, TIMER_TOOLTIP, raw_hover_id_ != IdNone && tip != nullptr, tip ? tip : L"", {}, animate)) {
                            if (animate) {
                                start_anim();
                            } else {
                                invalidate();
                            }
                        }
                        return 0;
                    }
                    case TIMER_GLASS:
                        if (!glass_active() || !live_visible()) {
                            set_glass_timer(false);
                            return 0;
                        }
                        if (glass_.poll_desktop(sh_.desktop_dupl, sh_.gfx, hwnd_)) {
                            full_dirty_ = true;
                            if (!modal_sizemove_ && !sh_.display_suspended && !sh_.test_mode) {
                                sync_glass_timer();
                            } else {
                                (void)render(false, false, true);
                                ValidateRect(hwnd_, nullptr);
                            }
                        }
                        return 0;
                    default:
                        break;
                }
                return 0;
            case WM_APP_REDRAW:
                redraw_posted_ = false;
                invalidate();
                return 0;
            case WM_CLOSE:
                if (should_allow_close(in_modal_)) hide();
                return 0;
            case WM_DESTROY:
                direct_manip_.shutdown();
                KillTimer(hwnd_, TIMER_CARET);
                KillTimer(hwnd_, TIMER_POLL);
                KillTimer(hwnd_, TIMER_DEVICE);
                KillTimer(hwnd_, TIMER_TOOLTIP);
                set_glass_timer(false);
                return 0;
            default:
                break;
        }
        return DefWindowProcW(hwnd_, msg, wp, lp);
    }

    Shared& sh_;
    HINSTANCE inst_ = nullptr;
    HWND hwnd_ = nullptr;
    std::atomic<HWND> atomic_hwnd_{nullptr};
    std::optional<WINDOWPLACEMENT> saved_placement_;
    bool saved_maximized_ = false;
    bool hiding_ = false;
    WindowTarget target_;
    LiquidGlassWindow glass_;
    wil::com_ptr<ID2D1Bitmap1> app_icon_;
    uint64_t app_icon_epoch_ = 0;
    std::vector<Hit> hits_;
    std::vector<Hit> scratch_hits_;
    struct StorageLayoutRow {
        float y;
        float h;
        float title_w;
        float title_h;
        float sub_h;
        float text_w;
        float actions_w;
        bool beside;
        bool badge_inline;
    };
    std::vector<StorageLayoutRow> storage_lay_scratch_;
    HCURSOR cursor_arrow_ = nullptr, cursor_hand_ = nullptr, cursor_ibeam_ = nullptr;
    bool rendering_ = false;
    bool dirty_ = false; // state changed since the last frame
    bool full_dirty_ = true;
    std::vector<D2D1_RECT_F> pending_dirty_;
    std::vector<D2D1_RECT_F> dirty_dips_scratch_;
    std::optional<D2D1_RECT_F> last_tooltip_dirty_;
    std::atomic<bool> redraw_posted_{false};

    int tab_ = 0;
    AnimFloat tab_anim_;
    AnimFloat sw_hotkey_;
    AnimFloat sw_startup_;
    bool startup_enabled_ = false;
    AnimFloat sw_hide_focus_;
    AnimFloat sw_hw_accel_;
    AnimFloat sw_auto_update_;
    int raw_hover_id_ = IdNone;
    int raw_hover_index_ = 0;
    HoverTracker hover_;
    WindowIcons icons_;
    HoverTooltip tooltip_;
    bool tracking_ = false;
    bool window_active_ = false;
    bool anim_active_ = false;
    bool in_sizemove_ = false;
    bool modal_sizemove_ = false;
    bool glass_timer_active_ = false;
    bool resize_pending_ = false;

    float scroll_ = 0.0f, target_scroll_ = 0.0f, content_h_ = 0.0f;
    D2D1_RECT_F view_rect_{};
    DirectManipulationScroller direct_manip_;
    std::chrono::steady_clock::time_point last_anim_ = std::chrono::steady_clock::now();
    static constexpr double DUP_MIN = 0.85;
    static constexpr double DUP_MAX = 1.00;
    static constexpr double DUP_STEP = 0.01;

    void update_dup_threshold_from_x(float dip_x) {
        const float track_l = dup_slider_rect_.left + 8.0f;
        const float track_r = std::max(track_l + 4.0f, dup_slider_rect_.right - 8.0f);
        const double ratio = std::clamp(static_cast<double>(dip_x - track_l) / static_cast<double>(track_r - track_l), 0.0, 1.0);
        const double raw = DUP_MIN + (ratio * (DUP_MAX - DUP_MIN));
        const double snapped = std::clamp(std::round(raw / DUP_STEP) * DUP_STEP, DUP_MIN, DUP_MAX);
        if (std::abs(snapped - sh_.settings.duplicate_threshold) >= 1e-6) {
            sh_.settings.duplicate_threshold = snapped;
            invalidate();
        }
    }

    void finish_dup_slider_drag() {
        dragging_dup_slider_ = false;
        release_capture_if_owned();
        sh_.save();
        if (sh_.search_settings_changed) sh_.search_settings_changed();
        invalidate();
    }

    bool dragging_scroll_ = false;
    bool dragging_dup_slider_ = false;
    D2D1_RECT_F dup_slider_rect_{};
    float drag_y_ = 0.0f, drag_scroll_start_ = 0.0f;
    D2D1_RECT_F scroll_thumb_{};

    TextField include_filter_field_;
    TextField exclude_field_;
    TextField exclude_filter_field_;
    std::wstring include_error_;
    std::wstring exclude_error_;
    std::wstring exclude_error_for_text_;
    TextField model_field_;
    TextField repo_field_;
    TextField batch_field_;
    TextField stale_notify_field_;
    TextField stale_repeat_field_;
    TextField arch_field_;
    TextField cuda_field_;
    TextField torch_field_;
    TextField py_ver_field_;
    TextField* active_field_ = nullptr;
    bool recording_hotkey_ = false;
    bool in_modal_ = false;

    struct ModelFiles {
        bool weights = false, tokenizer = false, ort = false, onnx = false;
        uint64_t weights_bytes = 0;
        bool operator==(const ModelFiles&) const = default;
    };

    std::vector<std::string> models_;
    std::vector<ModelStorageInfo> downloaded_models_;
    std::vector<DbCollectionInfo> db_collections_;
    uint64_t db_collections_seq_ = 0;
    bool last_db_ready_ = false;
    bool last_indexer_running_ = false;
    bool prune_checking_ = false;
    bool has_shared_tokenizer_ = false;
    ModelFiles model_files_;
    VenvInfo venv_;
    std::wstring venv_pkgs_;
    std::string model_job_target_;

    // Last: their threads are joined before anything above is destroyed
    Job venv_job_;
    Job model_job_;
    Job update_job_;
    std::jthread update_check_thread_;
};

} // namespace usyseek::ui
