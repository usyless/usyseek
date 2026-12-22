// usyseek-indexer.exe - on-demand scan + embedding.
// Lives only for the duration of an index run; the launcher kills it outright on stop.

#include <usyseek/cli.hpp>
#include <usyseek/ort_optimize.hpp>
#include <usyseek/settings.hpp>
#include <usyseek/notifications.hpp>
#include <usyseek/status.hpp>
#include <usyseek/db.hpp>
#include <usyseek/tag_sync.hpp>
#include <usyseek/indexer/everything_config.hpp>
#include <usyseek/indexer/media.hpp>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <format>
#include <fstream>
#include <future>
#include <mutex>
#include <print>
#include <set>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "resource.h"

using namespace usyseek;

namespace {

template <typename... Args>
void wlog(std::wformat_string<Args...> fmt, Args&&... args) {
    std::print("{}", to_utf8(std::format(fmt, std::forward<Args>(args)...)));
    std::fflush(stdout);
}

template <size_t N>
void copy_wstr(std::array<wchar_t, N>& dst, std::wstring_view src) noexcept {
    const size_t n = src.copy(dst.data(), N - 1);
    dst[n] = L'\0';
}

// ---------------------------------------------------------------------------------------------
// Status publishing
// ---------------------------------------------------------------------------------------------

struct Progress {
    std::optional<StatusBlock> block;
    StatusData d;
    std::chrono::steady_clock::time_point last_publish{};

    void phase(Phase p, std::wstring_view msg = {}) {
        d.phase = p;
        set_message(msg);
        publish(true);
        wlog(L"[{}] {}\n", phase_label(p), msg);
    }
    void set_message(std::wstring_view msg) noexcept {
        copy_wstr(d.message, msg);
    }
    void set_current(std::wstring_view path) noexcept {
        copy_wstr(d.current, path);
    }
    void publish(bool force = false) noexcept {
        const auto now = std::chrono::steady_clock::now();
        if (!force && now - last_publish < std::chrono::milliseconds(100)) return;
        last_publish = now;
        if (block) block->write(d);
    }
};

struct IndexerRuntime {
    Progress progress;
    HANDLE stop = nullptr;
    bool no_everything = false; // --no-everything: walk included folders directly
};

IndexerRuntime& runtime() noexcept {
    static IndexerRuntime r;
    return r;
}

bool stopping() noexcept {
    const HANDLE stop = runtime().stop;
    return stop && WaitForSingleObject(stop, 0) == WAIT_OBJECT_0;
}

// ---------------------------------------------------------------------------------------------
// Scope
// ---------------------------------------------------------------------------------------------

struct Scope {
    bool whole_pc = true;
    std::vector<std::wstring> includes;       // normalised
    std::vector<std::wstring> abs_excludes;   // normalised
    std::vector<std::wstring> name_excludes;  // "\name\" lowercase
    bool images = true;
    bool videos = true;
    uint32_t min_kb = 0;

    explicit Scope(const Settings& s) : whole_pc{s.whole_pc}, images{s.index_images}, videos{s.index_videos}, min_kb{s.min_file_kb} {
        for (const auto& d : s.include_dirs) {
            auto n = normalise_dir(to_wide(d));
            if (!n.empty()) includes.push_back(std::move(n));
        }
        const auto add_exclude = [this](std::wstring raw) {
            raw = trim(raw);
            if (raw.empty()) return;
            const bool absolute = raw.size() >= 2 && raw[1] == L':';
            if (absolute) {
                while (raw.size() > 2 && (raw.ends_with(L'*') || raw.ends_with(L'\\') || raw.ends_with(L'/'))) {
                    raw.pop_back();
                }
                abs_excludes.push_back(normalise_dir(raw));
            } else {
                std::wstring n = lower(raw);
                std::ranges::replace(n, L'/', L'\\');
                while (n.starts_with(L'*') || n.starts_with(L'\\')) n.erase(0, 1);
                while (n.ends_with(L'*') || n.ends_with(L'\\')) n.pop_back();
                if (!n.empty()) name_excludes.push_back(ulp::str::concat_strings(L"\\", n, L"\\"));
            }
        };
        for (const auto& d : locked_excludes()) add_exclude(d);
        for (const auto& d : s.exclude_dirs) add_exclude(to_wide(d));
    }

    [[nodiscard]] bool excluded_lower(std::wstring_view l) const noexcept {
        if (std::ranges::any_of(abs_excludes, [l](const std::wstring& e) noexcept {
                return l.size() > e.size() && l.starts_with(e) && l[e.size()] == L'\\';
            })) {
            return true;
        }
        return std::ranges::any_of(name_excludes, [l](const std::wstring& n) noexcept {
            return l.contains(n);
        });
    }

    [[nodiscard]] bool in_scope_lower(std::wstring_view l) const noexcept {
        if (excluded_lower(l)) return false;
        if (whole_pc) return true;
        return std::ranges::any_of(includes, [l](const std::wstring& i) noexcept {
            return l.size() > i.size() && l.starts_with(i) && l[i.size()] == L'\\';
        });
    }

    [[nodiscard]] bool excluded(std::wstring_view path) const {
        return excluded_lower(lower(path));
    }

    [[nodiscard]] bool in_scope(std::wstring_view path) const {
        return in_scope_lower(lower(path));
    }

    [[nodiscard]] std::set<wchar_t> drives() const {
        std::set<wchar_t> out;
        if (whole_pc) {
            const DWORD mask = GetLogicalDrives();
            for (int i = 0; i < 26; ++i) {
                if ((mask & (1u << static_cast<unsigned>(i))) == 0) continue;
                const auto drive = static_cast<wchar_t>(L'A' + i);
                const std::array<wchar_t, 4> root = {drive, L':', L'\\', 0};
                if (GetDriveTypeW(root.data()) != DRIVE_FIXED) continue;
                
                // Check if the entire drive root (e.g. "D:\" or "D:") is in abs_excludes
                const std::array<wchar_t, 5> probe = {drive, L':', L'\\', L'*', 0};
                if (!excluded(std::wstring_view{probe.data(), 4})) {
                    out.insert(drive);
                }
            }
        } else {
            for (const auto& i : includes) {
                if (i.size() >= 2 && i[1] == L':') {
                    const auto drive = static_cast<wchar_t>(towupper(i[0]));
                    const std::array<wchar_t, 5> probe = {drive, L':', L'\\', L'*', 0};
                    if (!excluded(std::wstring_view{probe.data(), 4})) {
                        out.insert(drive);
                    }
                }
            }
        }
        return out;
    }

    [[nodiscard]] std::wstring query() const {
        std::wstring q = L"file: ext:";
        bool first = true;
        const auto add = [&](auto&& list) {
            for (const auto e : list) {
                if (!first) q += L';';
                q += e;
                first = false;
            }
        };
        if (images) add(media::IMAGE_EXTS);
        if (videos) add(media::VIDEO_EXTS);
        if (min_kb > 0) append_to(q, L" ", usyseek::indexer::build_everything_min_size_filter(min_kb));
        if (!whole_pc && !includes.empty()) {
            q += L" <";
            for (size_t i = 0; i < includes.size(); ++i) {
                if (i) q += L'|';
                append_to(q, L"path:\"", includes[i], L"\\\"");
            }
            q += L'>';
        }
        for (const auto& e : abs_excludes) append_to(q, L" !path:\"", e, L"\\\"");
        for (const auto& n : name_excludes) append_to(q, L" !path:\"", n, L"\"");
        return q;
    }

    [[nodiscard]] std::wstring everything_exclude_folders() const {
        return usyseek::indexer::format_everything_exclude_folders(abs_excludes, name_excludes);
    }
};

// ---------------------------------------------------------------------------------------------
// Everything
// ---------------------------------------------------------------------------------------------

struct FileEntry {
    std::wstring path;
    uint64_t size = 0;
    int64_t mtime = 0;
    int kind = 0;
    uint64_t id = 0;
    std::vector<std::string> tags;
};

bool file_matches_bytes(const fs::path& path, std::span<const char> expected) {
    std::error_code ec;
    const auto sz = fs::file_size(path, ec);
    if (ec || sz != expected.size()) return false;

    std::ifstream file(path, std::ios::binary);
    if (!file) return false;

    std::array<char, 16384> buf; // NOLINT(cppcoreguidelines-pro-type-member-init)
    size_t offset = 0;
    while (offset < expected.size()) {
        const size_t chunk = std::min(buf.size(), expected.size() - offset);
        if (!file.read(buf.data(), static_cast<std::streamsize>(chunk))) return false;
        if (std::memcmp(buf.data(), expected.data() + offset, chunk) != 0) return false;
        offset += chunk;
    }
    return true;
}

bool write_everything_exe(const fs::path& target) {
    const HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_EVERYTHING_EXE), RT_RCDATA);
    if (!res) return false;
    const HGLOBAL loaded = LoadResource(nullptr, res);
    if (!loaded) return false;
    const auto* ptr = static_cast<const char*>(LockResource(loaded));
    const DWORD size = SizeofResource(nullptr, res);
    if (!ptr || size == 0) return false;

    const std::span<const char> embedded{ptr, size};
    if (file_matches_bytes(target, embedded)) return true;

    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);

    fs::path tmp = target;
    tmp += L".tmp";
    if (!ulp::fs::write(tmp, embedded)) {
        fs::remove(tmp, ec);
        return false;
    }

    // Retry briefly in case a just-closed Everything.exe process is still releasing its image lock.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (true) {
        if (MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING) != 0) {
            return true;
        }
        if (stopping() || std::chrono::steady_clock::now() >= deadline) {
            fs::remove(tmp, ec);
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
}

bool write_everything_lean_config(const fs::path& target) {
    const std::string cfg = usyseek::indexer::build_everything_lean_config();
    if (const auto existing = ulp::fs::read_as_bytes(target);
        existing && *existing == cfg) {
        return true;
    }
    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);
    return ulp::fs::write(target, std::string_view{cfg});
}

[[nodiscard]] int kind_of_lower(std::wstring_view lower_path, bool allow_images, bool allow_videos) noexcept {
    const auto dot = lower_path.find_last_of(L'.');
    if (dot == std::wstring_view::npos) return -1;
    const auto slash = lower_path.find_last_of(L'\\');
    if (slash != std::wstring_view::npos && dot < slash) return -1;
    const std::wstring_view ext = lower_path.substr(dot + 1);
    if (allow_images) {
        for (const auto e : media::IMAGE_EXTS) if (ext == e) return 0;
    }
    if (allow_videos) {
        for (const auto e : media::VIDEO_EXTS) if (ext == e) return 1;
    }
    return -1;
}

class EverythingSession {
public:
    EverythingSession() = default;
    EverythingSession(const EverythingSession&) = delete;
    EverythingSession& operator=(const EverythingSession&) = delete;
    EverythingSession(EverythingSession&&) = delete;
    EverythingSession& operator=(EverythingSession&&) = delete;
    ~EverythingSession() { close_and_wait(); }

    bool open(const Scope& scope, std::wstring& error) {
        const auto drives = scope.drives();
        if (drives.empty() || (!scope.images && !scope.videos)) {
            empty_ = true;
            return true;
        }
        empty_ = false;

        // Always run our own private Everything instance (never use or interfere with a user-running instance)
        const fs::path everything_dir = data_dir() / L"Everything";
        const fs::path exe = everything_dir / L"Everything.exe";

        owned_ = std::make_unique<ulp::Everything3>(ulp::everything3::InstanceName{EVERYTHING_INSTANCE}, exe);

        // If a prior private Everything instance is still running or flushing its DB on exit, close it
        // before updating Everything.exe or launching a new instance so the binary is not locked on disk
        // and CLI arguments are not forwarded into a dying process.
        if (owned_->is_ipc_running()) {
            owned_->close_everything(true);
            const auto exit_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (owned_->is_ipc_running() && !stopping() && std::chrono::steady_clock::now() < exit_deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }
            if (stopping()) {
                error = L"Stopped";
                return false;
            }
        }

        if (!write_everything_exe(exe)) {
            error = L"Could not extract Everything.exe";
            return false;
        }

        const fs::path lean_ini = everything_dir / L"everything-lean.ini";
        std::wstring lean_ini_arg;
        if (write_everything_lean_config(lean_ini)) {
            lean_ini_arg = lean_ini.wstring();
        } else {
            wlog(L"Could not write lean Everything config, continuing with defaults\n");
        }

        std::wstring vols;
        for (const wchar_t d : drives) {
            if (!vols.empty()) vols += L';';
            vols += d;
            vols += L':';
        }

        const std::wstring args = usyseek::indexer::build_everything_args(vols, scope.everything_exclude_folders(), lean_ini_arg);

        bool launched = false;
        const auto status = owned_->try_load(
            args,
            [&] { launched = true; },
            std::chrono::milliseconds(0)
        );
        if (status == ulp::Everything3::LoadStatus::UACRejected) {
            error = L"Everything needs administrator access to read the drive index";
            return false;
        }
        if (status == ulp::Everything3::LoadStatus::Success) {
            wait_for_db_idle();
            if (stopping()) {
                owned_->close_everything(false);
                error = L"Stopped";
                return false;
            }
            return true;
        }
        if (!launched) {
            error = L"Everything failed to start";
            return false;
        }

        // Poll in short slices so stopping() cancels startup promptly instead of blocking for minutes.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(5);
        while (!stopping()) {
            if (owned_->wait_for_load(std::chrono::milliseconds(50))) {
                wait_for_db_idle();
                if (stopping()) break;
                return true;
            }
            const DWORD err = Everything3_GetLastError();
            if (err != EVERYTHING3_OK &&
                err != EVERYTHING3_ERROR_IPC_PIPE_NOT_FOUND &&
                err != EVERYTHING3_ERROR_DISCONNECTED &&
                err != EVERYTHING3_ERROR_SHUTDOWN) {
                owned_->close_everything(false);
                error = L"Everything failed to start";
                return false;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                owned_->close_everything(false);
                error = L"Everything timed out while loading index";
                return false;
            }
        }

        owned_->close_everything(false);
        error = L"Stopped";
        return false;
    }

    std::vector<FileEntry> query(const Scope& scope, std::wstring& error) {
        std::vector<FileEntry> out;
        if (empty_ || !owned_) return out;

        const auto& client = owned_->client();
        if (!client) {
            error = L"Everything client not connected";
            return out;
        }

        ulp::everything3::SearchState state;
        if (!state) {
            error = L"Everything search state failed";
            return out;
        }

        // Request server-side sorting only when Everything has a fast sort index for path order.
        bool sorted_on_server = false;
        if (client.is_property_fast_sort(ulp::everything3::PropertyId::Path)) {
            state.add_sort(ulp::everything3::PropertyId::Path, true);
            if (client.is_property_fast_sort(ulp::everything3::PropertyId::Name)) {
                state.add_sort(ulp::everything3::PropertyId::Name, true);
            }
            sorted_on_server = true;
        } else if (client.is_property_fast_sort(ulp::everything3::PropertyId::FullPath)) {
            state.add_sort(ulp::everything3::PropertyId::FullPath, true);
            sorted_on_server = true;
        }

        state.set_text(scope.query())
             .request_properties(
                 ulp::everything3::PropertyId::FullPath,
                 ulp::everything3::PropertyId::Size,
                 ulp::everything3::PropertyId::DateModified
             );

        struct StopWaitGuard {
            HANDLE handle = nullptr;
            StopWaitGuard() = default;
            StopWaitGuard(const StopWaitGuard&) = delete;
            StopWaitGuard& operator=(const StopWaitGuard&) = delete;
            StopWaitGuard(StopWaitGuard&&) = delete;
            StopWaitGuard& operator=(StopWaitGuard&&) = delete;
            ~StopWaitGuard() { release(); }
            void release() noexcept {
                if (handle) {
                    if (!UnregisterWaitEx(handle, INVALID_HANDLE_VALUE)) {
                        // Best effort when tearing down wait registration.
                    }
                    handle = nullptr;
                }
            }
        } stop_guard;

        if (const HANDLE stop = runtime().stop) {
            RegisterWaitForSingleObject(
                &stop_guard.handle,
                stop,
                [](PVOID param, BOOLEAN) {
                    Everything3_ShutdownClient(static_cast<EVERYTHING3_CLIENT*>(param));
                },
                client.native_handle(),
                INFINITE,
                WT_EXECUTEONLYONCE
            );
        }

        wait_for_db_idle(std::chrono::seconds(30));
        if (stopping()) {
            stop_guard.release();
            error = L"Stopped";
            return out;
        }

        const bool usn_synced = wait_for_usn_fence(client, scope, std::chrono::seconds(60));
        if (stopping()) {
            stop_guard.release();
            error = L"Stopped";
            return out;
        }

        ulp::everything3::ResultList results = client.search(state);
        if (!results) {
            stop_guard.release();
            error = stopping() ? L"Stopped" : L"Everything query failed";
            return out;
        }

        // Fallback when any volume could not be fenced via the NTFS/ReFS USN journal
        // (e.g. non-USN filesystem, read-only volume, or fence timeout): wait for
        // DB busy / monitor result changes to settle and re-fetch updated results.
        if (!usn_synced) {
            constexpr auto settle_quiet = std::chrono::milliseconds(500);
            constexpr auto settle_max = std::chrono::seconds(10);
            const auto max_deadline = std::chrono::steady_clock::now() + settle_max;
            auto quiet_deadline = std::chrono::steady_clock::now() + settle_quiet;

            while (!stopping() && std::chrono::steady_clock::now() < max_deadline) {
                const bool busy = owned_->is_ipc_db_busy();
                const bool changed = client.is_result_list_change();
                if (busy || changed) {
                    if (busy) {
                        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::max(std::chrono::steady_clock::duration::zero(), max_deadline - std::chrono::steady_clock::now()));
                        wait_for_db_idle(rem);
                    }
                    if (stopping()) break;
                    if (auto updated = client.get_results(state)) {
                        results = std::move(updated);
                    }
                    quiet_deadline = std::chrono::steady_clock::now() + settle_quiet;
                    continue;
                }
                if (std::chrono::steady_clock::now() >= quiet_deadline) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }
        } else if (owned_->is_ipc_db_busy() || client.is_result_list_change()) {
            // Catch a concurrent DB rebuild/update commit that landed right as the query ran.
            wait_for_db_idle(std::chrono::seconds(5));
            if (!stopping()) {
                if (auto updated = client.get_results(state)) {
                    results = std::move(updated);
                }
            }
        }
        stop_guard.release();
        if (stopping()) {
            error = L"Stopped";
            return out;
        }

        const EVERYTHING3_RESULT_LIST* raw = results.native_handle();
        const std::size_t count = results.viewport_count();
        const std::size_t reserve_count = results.file_count();
        out.reserve(reserve_count > 0 && reserve_count <= count ? reserve_count : count);

        const uint64_t min_bytes = static_cast<uint64_t>(scope.min_kb) * 1024;
        std::wstring path_buf(1024, L'\0');
        std::wstring lower_buf;
        lower_buf.reserve(1024);

        for (std::size_t i = 0; i < count; ++i) {
            if ((i & 1023u) == 1023u && stopping()) {
                out.clear();
                return out;
            }
            if (Everything3_IsFolderResult(raw, i) != FALSE) continue;

            std::size_t len = Everything3_GetResultFullPathNameW(raw, i, path_buf.data(), path_buf.size());
            if (len >= path_buf.size() - 1) {
                const std::size_t req = Everything3_GetResultFullPathNameW(raw, i, nullptr, 0);
                if (req <= 1) continue;
                if (req > path_buf.size()) {
                    path_buf.resize(req);
                    len = Everything3_GetResultFullPathNameW(raw, i, path_buf.data(), path_buf.size());
                }
            }
            if (len == 0) continue;

            lower_buf.assign(path_buf.data(), len);
            CharLowerBuffW(lower_buf.data(), static_cast<DWORD>(len));
            const std::wstring_view lpath{lower_buf.data(), len};

            const int kind = kind_of_lower(lpath, scope.images, scope.videos);
            if (kind < 0 || !scope.in_scope_lower(lpath)) continue;

            std::uint64_t raw_size = Everything3_GetResultSize(raw, i);
            std::uint64_t raw_dm = Everything3_GetResultDateModified(raw, i);

            // If Everything has not yet gathered size or mtime for a newly created/locked file,
            // fall back to a direct Win32 stat so we neither drop it nor record bogus zeros.
            if (raw_size == EVERYTHING3_UINT64_MAX || raw_dm == EVERYTHING3_UINT64_MAX) {
                WIN32_FILE_ATTRIBUTE_DATA fad{};
                if (!GetFileAttributesExW(path_buf.data(), GetFileExInfoStandard, &fad) ||
                    (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                    continue;
                }
                if (raw_size == EVERYTHING3_UINT64_MAX) {
                    raw_size = (static_cast<std::uint64_t>(fad.nFileSizeHigh) << 32u) | fad.nFileSizeLow;
                }
                if (raw_dm == EVERYTHING3_UINT64_MAX) {
                    raw_dm = (static_cast<std::uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32u) |
                             fad.ftLastWriteTime.dwLowDateTime;
                }
            }
            if (min_bytes > 0 && raw_size < min_bytes) continue;

            auto& e = out.emplace_back();
            e.path.assign(path_buf.data(), len);
            e.size = raw_size;
            e.mtime = filetime_to_unix(raw_dm);
            e.kind = kind;
            e.id = rapidhash(lower_buf.data(), len * sizeof(wchar_t));
        }

        if (!sorted_on_server && out.size() > 1) {
            std::ranges::sort(out, {}, &FileEntry::path);
        }

        return out;
    }

private:
    /// Drops a unique non-empty hidden temp sentinel file on each indexed NTFS/ReFS volume and waits
    /// until Everything's RAM index AND search engine observe all of them with their real size and
    /// date modified populated. Because Everything 1.5 ingests NTFS USN records in two stages
    /// (filename insertion followed by asynchronous `fd` size/mtime updates), verifying the sentinel's
    /// non-zero byte size + valid mtime guarantees both stages have committed for every prior USN
    /// record on every volume. Returns true only when every drive in `scope.drives()` was fenced and observed.
    [[nodiscard]] bool wait_for_usn_fence(
        const ulp::everything3::Client& client,
        const Scope& scope,
        std::chrono::milliseconds timeout
    ) const {
        struct Sentinel {
            std::wstring path;
            std::wstring lower_path;
            std::uint64_t expected_size = 0;
            wchar_t drive = 0;
        };
        struct UsnFence {
            std::vector<Sentinel> sentinels;
            UsnFence() = default;
            UsnFence(const UsnFence&) = delete;
            UsnFence& operator=(const UsnFence&) = delete;
            UsnFence(UsnFence&&) = delete;
            UsnFence& operator=(UsnFence&&) = delete;
            ~UsnFence() { cleanup(); }
            void cleanup() noexcept {
                for (const auto& s : sentinels) {
                    DeleteFileW(s.path.c_str());
                }
                sentinels.clear();
            }
        } fence;

        const auto drives = scope.drives();
        if (drives.empty()) return true;

        static constexpr std::array<const KNOWNFOLDERID*, 7> known_ids = {
            &FOLDERID_RoamingAppData,
            &FOLDERID_Public,
            &FOLDERID_Profile,
            &FOLDERID_Pictures,
            &FOLDERID_Documents,
            &FOLDERID_Downloads,
            &FOLDERID_Desktop,
        };
        std::vector<std::wstring> known_dirs;
        known_dirs.reserve(known_ids.size() + 1);
        for (const KNOWNFOLDERID* id : known_ids) {
            std::wstring p = known_folder(*id);
            if (!p.empty()) known_dirs.push_back(std::move(p));
        }
        std::array<wchar_t, MAX_PATH + 2> temp_buf{};
        const DWORD temp_len = GetTempPathW(static_cast<DWORD>(temp_buf.size()), temp_buf.data());
        if (temp_len > 0 && temp_len < temp_buf.size()) {
            known_dirs.emplace_back(temp_buf.data(), temp_len);
        }

        const std::uint32_t pid = GetCurrentProcessId();
        const auto base_nonce = static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        std::uint64_t seq = 0;

        bool all_fenced = true;
        fence.sentinels.reserve(drives.size());

        for (const wchar_t drive : drives) {
            const std::array<wchar_t, 4> root = {drive, L':', L'\\', L'\0'};
            std::array<wchar_t, 32> fs_name{};
            if (!GetVolumeInformationW(
                    root.data(), nullptr, 0, nullptr, nullptr, nullptr,
                    fs_name.data(), static_cast<DWORD>(fs_name.size())) ||
                !usyseek::indexer::is_usn_journal_filesystem(fs_name.data())) {
                wlog(L"Everything USN fence skipped for {}:\\ (filesystem '{}')\n", drive, fs_name.data());
                all_fenced = false;
                continue;
            }

            const auto sentinel_name = usyseek::indexer::make_usn_sentinel_name(pid, base_nonce + seq++);
            const auto try_dir = [&](std::wstring_view dir) -> bool {
                if (dir.size() < 2 || dir[1] != L':' || static_cast<wchar_t>(towupper(dir[0])) != drive) {
                    return false;
                }
                std::wstring probe = usyseek::indexer::join_sentinel_path(dir, sentinel_name);
                if (probe.empty() || scope.excluded(probe)) return false;

                wil::unique_hfile h{CreateFileW(
                    probe.c_str(),
                    GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr,
                    CREATE_NEW,
                    FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_TEMPORARY,
                    nullptr)};
                if (!h) return false;

                constexpr std::string_view payload = usyseek::indexer::USN_SENTINEL_PAYLOAD;
                DWORD written = 0;
                const BOOL wrote = WriteFile(
                    h.get(),
                    payload.data(),
                    static_cast<DWORD>(payload.size()),
                    &written,
                    nullptr);
                // Close immediately so Windows emits USN_REASON_FILE_CREATE | USN_REASON_DATA_EXTEND | USN_REASON_CLOSE.
                h.reset();
                if (!wrote || written != payload.size()) {
                    DeleteFileW(probe.c_str());
                    return false;
                }

                std::wstring lprobe = lower(probe);
                fence.sentinels.push_back(Sentinel{
                    .path = std::move(probe),
                    .lower_path = std::move(lprobe),
                    .expected_size = payload.size(),
                    .drive = drive,
                });
                return true;
            };

            bool placed = false;
            if (!scope.whole_pc) {
                for (const auto& inc : scope.includes) {
                    if (try_dir(inc)) {
                        placed = true;
                        break;
                    }
                }
            }
            if (!placed) {
                for (const auto& kd : known_dirs) {
                    if (try_dir(kd)) {
                        placed = true;
                        break;
                    }
                }
            }
            if (!placed) {
                placed = try_dir(std::wstring_view{root.data(), 3});
            }
            if (!placed) {
                // Fallback for drives whose root directory denies write access to standard users:
                // probe up to 64 top-level non-excluded, non-system, non-reparse directories.
                const std::array<wchar_t, 5> pattern = {drive, L':', L'\\', L'*', L'\0'};
                WIN32_FIND_DATAW fd{};
                const wil::unique_hfind hfind{FindFirstFileExW(
                    pattern.data(), FindExInfoBasic, &fd, FindExSearchLimitToDirectories, nullptr, FIND_FIRST_EX_LARGE_FETCH)};
                if (hfind) {
                    std::size_t scanned = 0;
                    do {
                        if (++scanned > 64) break;
                        if (fd.cFileName[0] == L'.' &&
                            (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
                            continue;
                        }
                        constexpr DWORD skip_attrs =
                            static_cast<DWORD>(FILE_ATTRIBUTE_REPARSE_POINT) | static_cast<DWORD>(FILE_ATTRIBUTE_SYSTEM);
                        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
                            (fd.dwFileAttributes & skip_attrs) != 0) {
                            continue;
                        }
                        std::wstring sub;
                        append_to(sub, std::wstring_view{root.data(), 3}, std::wstring_view{fd.cFileName});
                        if (try_dir(sub)) {
                            placed = true;
                            break;
                        }
                    } while (FindNextFileW(hfind.get(), &fd));
                }
            }
            if (!placed) {
                wlog(L"Everything USN fence could not place sentinel on {}:\\\n", drive);
                all_fenced = false;
            }
        }

        if (fence.sentinels.empty()) return false;

        std::vector<std::size_t> pending;
        pending.reserve(fence.sentinels.size());
        for (std::size_t i = 0; i < fence.sentinels.size(); ++i) {
            pending.push_back(i);
        }

        const auto is_fatal_ipc_error = [](DWORD err) noexcept {
            return err == EVERYTHING3_ERROR_DISCONNECTED ||
                   err == EVERYTHING3_ERROR_SHUTDOWN ||
                   err == EVERYTHING3_ERROR_IPC_PIPE_NOT_FOUND ||
                   err == EVERYTHING3_ERROR_CANCELLED;
        };

        // Phase 1: Wait until Everything's RAM index reports every sentinel with its non-zero
        // byte size and valid mtime populated (proving both USN filename and async `fd` updates ran).
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        bool ipc_error = false;
        while (!pending.empty() && !stopping()) {
            std::erase_if(pending, [&](std::size_t idx) {
                const Sentinel& s = fence.sentinels[idx];
                if (const auto fd = client.get_file_attributes_ex(s.path)) {
                    const std::uint64_t indexed_size =
                        (static_cast<std::uint64_t>(fd->nFileSizeHigh) << 32u) | fd->nFileSizeLow;
                    const std::uint64_t indexed_mtime =
                        (static_cast<std::uint64_t>(fd->ftLastWriteTime.dwHighDateTime) << 32u) |
                        fd->ftLastWriteTime.dwLowDateTime;
                    return usyseek::indexer::is_usn_sentinel_metadata_ready(indexed_size, indexed_mtime, s.expected_size);
                }
                if (is_fatal_ipc_error(Everything3_GetLastError())) {
                    ipc_error = true;
                }
                return false;
            });
            if (pending.empty() || ipc_error || stopping()) break;
            if (std::chrono::steady_clock::now() >= deadline) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }

        // Phase 2: Confirm DB is idle and verify all sentinels (with size + mtime) through
        // Everything3_Search itself before cleaning them up, guaranteeing the search index view
        // reflects every volume's committed metadata.
        bool search_verified = false;
        if (pending.empty() && !ipc_error && !stopping()) {
            const auto rem_ms = [&] {
                return std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::max(std::chrono::steady_clock::duration::zero(), deadline - std::chrono::steady_clock::now()));
            };
            wait_for_db_idle(rem_ms());

            ulp::everything3::SearchState probe_state;
            if (probe_state && !stopping()) {
                std::wstring probe_query;
                append_to(probe_query, L"file: ext:", usyseek::indexer::USN_SENTINEL_EXT);
                probe_state.set_text(probe_query)
                           .request_properties(
                               ulp::everything3::PropertyId::FullPath,
                               ulp::everything3::PropertyId::Size,
                               ulp::everything3::PropertyId::DateModified
                           );

                std::unordered_map<std::wstring_view, std::uint64_t> expected;
                expected.reserve(fence.sentinels.size());
                for (const auto& s : fence.sentinels) {
                    expected.emplace(s.lower_path, s.expected_size);
                }

                std::wstring path_buf(512, L'\0');
                std::wstring lower_buf;
                lower_buf.reserve(512);
                bool first_search = true;

                while (!stopping()) {
                    if (owned_ && owned_->is_ipc_db_busy()) {
                        wait_for_db_idle(rem_ms());
                        if (stopping()) break;
                    }

                    const ulp::everything3::ResultList res =
                        first_search ? client.search(probe_state) : client.get_results(probe_state);
                    first_search = false;
                    if (!res) {
                        if (is_fatal_ipc_error(Everything3_GetLastError())) {
                            ipc_error = true;
                            break;
                        }
                    } else {
                        const EVERYTHING3_RESULT_LIST* raw = res.native_handle();
                        const std::size_t n = res.viewport_count();
                        std::size_t matched = 0;
                        for (std::size_t i = 0; i < n; ++i) {
                            if (Everything3_IsFolderResult(raw, i) != FALSE) continue;
                            std::size_t len = Everything3_GetResultFullPathNameW(raw, i, path_buf.data(), path_buf.size());
                            if (len >= path_buf.size() - 1) {
                                const std::size_t req = Everything3_GetResultFullPathNameW(raw, i, nullptr, 0);
                                if (req <= 1) continue;
                                if (req > path_buf.size()) {
                                    path_buf.resize(req);
                                    len = Everything3_GetResultFullPathNameW(raw, i, path_buf.data(), path_buf.size());
                                }
                            }
                            if (len == 0) continue;
                            lower_buf.assign(path_buf.data(), len);
                            CharLowerBuffW(lower_buf.data(), static_cast<DWORD>(len));
                            const auto it = expected.find(std::wstring_view{lower_buf.data(), len});
                            if (it == expected.end()) continue;

                            const std::uint64_t raw_size = Everything3_GetResultSize(raw, i);
                            const std::uint64_t raw_dm = Everything3_GetResultDateModified(raw, i);
                            if (usyseek::indexer::is_usn_sentinel_metadata_ready(raw_size, raw_dm, it->second)) {
                                ++matched;
                            }
                        }
                        if (matched == expected.size()) {
                            search_verified = true;
                            break;
                        }
                    }
                    if (std::chrono::steady_clock::now() >= deadline) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(25));
                }
            }
        }

        fence.cleanup();
        if ((!pending.empty() || !search_verified) && !stopping()) {
            wlog(L"Everything USN fence did not confirm {} volume(s) before timeout (search_verified={}); using fallback settle\n",
                 pending.size(), search_verified ? L"true" : L"false");
        }
        return all_fenced && pending.empty() && search_verified && !ipc_error && !stopping();
    }

    void close_and_wait() noexcept {
        if (!owned_) return;
        const bool was_stopping = stopping();
        owned_->close_everything(!was_stopping);
        if (!was_stopping) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (owned_->is_ipc_running() && !stopping() && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }
        }
        owned_.reset();
    }

    bool wait_for_db_idle(std::chrono::milliseconds timeout = std::chrono::minutes(2)) const {
        if (!owned_) return true;
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!stopping()) {
            if (!owned_->is_ipc_db_busy()) return true;
            if (std::chrono::steady_clock::now() >= deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        return false;
    }

    bool empty_ = false;
    std::unique_ptr<ulp::Everything3> owned_;
};

std::vector<FileEntry> walk_dirs(const Scope& scope) {
    std::vector<FileEntry> out;
    std::vector<std::wstring> stack{scope.includes.begin(), scope.includes.end()};
    const uint64_t min_bytes = static_cast<uint64_t>(scope.min_kb) * 1024;
    size_t reparse_skipped = 0;
    while (!stack.empty() && !stopping()) {
        const std::wstring dir = std::move(stack.back());
        stack.pop_back();
        WIN32_FIND_DATAW fd;
        const wil::unique_hfind h{FindFirstFileExW(ulp::str::concat_strings(dir, L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH)};
        if (!h) {
            const DWORD err = GetLastError();
            if (err != ERROR_FILE_NOT_FOUND && err != ERROR_NO_MORE_FILES) {
                const std::string utf8_dir = to_utf8(dir);
                push_notification_to_disk(
                    "warning", "Indexer", "Could not read folder",
                    ulp::str::concat_strings(utf8_dir, ": ", win32_error_utf8(err)),
                    ulp::str::concat_strings("walk-", utf8_dir), true);
            }
            continue;
        }
        do {
            if (fd.cFileName[0] == L'.' && (fd.cFileName[1] == 0 || (fd.cFileName[1] == L'.' && fd.cFileName[2] == 0))) continue;
            std::wstring path = ulp::str::concat_strings(dir, L"\\", fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                ++reparse_skipped;
                continue;
            }
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (!scope.excluded(ulp::str::concat_strings(path, L"\\x"))) stack.push_back(std::move(path));
                continue;
            }
            FileEntry e;
            e.kind = media::kind_of(path);
            if (e.kind < 0 || (e.kind == 0 && !scope.images) || (e.kind == 1 && !scope.videos)) continue;
            e.size = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32u) | fd.nFileSizeLow;
            if (e.size < min_bytes || !scope.in_scope(path)) continue;
            e.mtime = filetime_to_unix((static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32u) | fd.ftLastWriteTime.dwLowDateTime);
            e.id = path_id(path);
            e.path = std::move(path);
            out.push_back(std::move(e));
        } while (FindNextFileW(h.get(), &fd));
    }
    if (reparse_skipped > 0) {
        push_notification_to_disk(
            "info", "Indexer", "Skipped symlinks / junctions",
            ulp::str::concat_strings("Skipped ", to_fixed_str(reparse_skipped), " symlink/junction entries during folder traversal."),
            "walk-reparse", true);
    }
    return out;
}

// ---------------------------------------------------------------------------------------------
// Failure cache (files that cannot be decoded are not retried until they change)
// ---------------------------------------------------------------------------------------------

struct FailureCache {
    fs::path path;
    std::unordered_map<uint64_t, FailedFile> entries;
    bool dirty = false;

    explicit FailureCache(std::string_view coll) : path{failed_path(coll)} {
        for (auto& f : load_failed_files(coll)) {
            entries[f.id] = std::move(f);
        }
    }
    [[nodiscard]] bool known(const FileEntry& e) {
        const auto it = entries.find(e.id);
        if (it == entries.end() || it->second.mtime != e.mtime || it->second.size != e.size) return false;
        if (it->second.path.empty()) it->second.path = e.path;
        return true;
    }
    void add(const FileEntry& e, std::wstring_view reason = L"Decode failed (corrupt or unsupported media)") {
        std::wstring clean{reason};
        for (wchar_t& c : clean) {
            if (c == L'\t' || c == L'\r' || c == L'\n') c = L' ';
        }
        entries[e.id] = FailedFile{.id = e.id, .mtime = e.mtime, .size = e.size, .path = e.path, .reason = std::move(clean)};
        dirty = true;
    }
    void remove(uint64_t id) {
        if (entries.erase(id) > 0) dirty = true;
    }
    void prune(const Scope& scope) {
        const size_t removed = std::erase_if(entries, [&](const auto& kv) {
            const auto& f = kv.second;
            if (f.path.empty()) return false;
            return !scope.in_scope(f.path) || GetFileAttributesW(f.path.c_str()) == INVALID_FILE_ATTRIBUTES;
        });
        if (removed > 0) dirty = true;
    }
    void save() {
        std::string out;
        for (const auto& [id, f] : entries) {
            append_to(out,
                      to_fixed_str(id), "\t",
                      to_fixed_str(f.mtime), "\t",
                      to_fixed_str(f.size), "\t",
                      f.path, "\t",
                      f.reason.empty() ? std::wstring_view{L"Decode failed"} : std::wstring_view{f.reason}, "\n");
        }
        if (write_file_atomic(path, std::string_view{out})) {
            dirty = false;
        } else {
            push_notification_to_disk(
                "error", "Indexer", "Failed to save failed-files log",
                concat_utf8("Could not write ", path, " (", win32_error_utf8(GetLastError()), ")."),
                "save-failed-log", true);
        }
    }
    void save_if_dirty() {
        if (dirty) save();
    }
};

// ---------------------------------------------------------------------------------------------
// Pipeline
// ---------------------------------------------------------------------------------------------

template <typename T>
class BoundedQueue {
public:
    explicit BoundedQueue(size_t cap) : cap_{cap} {}

    bool push(T v) {
        std::unique_lock lk{m_};
        not_full_.wait(lk, [&] { return q_.size() < cap_ || closed_; });
        if (closed_) return false;
        q_.push_back(std::move(v));
        not_empty_.notify_one();
        return true;
    }
    // false = timeout or closed-and-empty (check done())
    bool pop(T& out, std::chrono::milliseconds timeout) {
        std::unique_lock lk{m_};
        if (!not_empty_.wait_for(lk, timeout, [&] { return !q_.empty() || closed_; })) return false;
        if (q_.empty()) return false;
        out = std::move(q_.front());
        q_.pop_front();
        not_full_.notify_one();
        return true;
    }
    void close() noexcept {
        const std::scoped_lock lk{m_};
        closed_ = true;
        not_full_.notify_all();
        not_empty_.notify_all();
    }
    [[nodiscard]] bool done() noexcept {
        const std::scoped_lock lk{m_};
        return closed_ && q_.empty();
    }

private:
    std::mutex m_;
    std::condition_variable not_full_, not_empty_;
    std::deque<T> q_;
    size_t cap_;
    bool closed_ = false;
};

struct DecodedItem {
    size_t index = 0;
    std::optional<media::Decoded> data;
    std::wstring reason;
};

std::vector<std::string> ancestors_of(std::wstring_view path) {
    const std::string lu = to_utf8(lower(path));
    const auto depth = static_cast<size_t>(std::ranges::count(lu, '\\'));
    std::vector<std::string> out;
    out.reserve(depth);
    // '\\' (0x5C) is single-byte ASCII and never appears inside multi-byte UTF-8 sequences.
    for (size_t pos = lu.find('\\'); pos != std::string::npos; pos = lu.find('\\', pos + 1)) {
        out.emplace_back(lu.data(), pos);
    }
    return out;
}

MediaPayload make_payload(const FileEntry& e, const media::Decoded& d) {
    MediaPayload p;
    p.p = to_utf8(e.path);
    const auto slash = p.p.rfind('\\');
    p.n = (slash == std::string::npos) ? p.p : p.p.substr(slash + 1);
    p.a = ancestors_of(e.path);
    p.k = e.kind;
    p.m = e.mtime;
    p.s = e.size;
    p.w = d.width;
    p.h = d.height;
    p.d = d.duration_ms;
    p.t = e.tags;
    return p;
}

} // namespace

namespace usyseek {

struct PyLoadCfg {
    std::string model_dir;
    std::string model_name;
    std::string device;
    std::string dtype;
};
struct PyLoadReq {
    std::string cmd = "load";
    PyLoadCfg cfg;
};
struct PyExportReq {
    std::string cmd = "export_text";
    std::string model_dir;
    std::string model_name;
};
struct PySuggestReq {
    std::string cmd = "suggest_batch";
    uint32_t limit = 128;
};
struct PyBenchmarkReq {
    std::string cmd = "benchmark_batch";
    uint32_t limit = 128;
};
struct PyEmbedReq {
    std::string cmd = "embed";
    std::string shm;
    uint64_t shm_bytes = 0;
    uint32_t frames = 0;
};
struct PyEmbedItem {
    uint32_t frames = 1;
    uint32_t width = 0;
    uint32_t height = 0;
    bool video = false;
};
struct PyEmbedItemsReq {
    std::string cmd = "embed";
    std::string shm;
    uint64_t shm_bytes = 0;
    std::vector<PyEmbedItem> items;
};
struct PyLoadInfo {
    uint32_t size = 0;
    uint32_t video_size = 0;
    uint32_t video_frames = 8;
    uint32_t grid_unit = 1;
    uint32_t dim = 0;
    std::string resize_mode;
    bool variable_size = false;
    bool native_video = false;
    std::string device;
    std::string backend;
    std::string dtype;
    bool fallback_cpu = false;
};
struct PyResp {
    bool ok = false;
    std::string error;
    PyLoadInfo info{};
    std::string path;
    uint32_t batch = 16;
    uint32_t hint = 0;
};

} // namespace usyseek

namespace {

struct PyVision {
    uint32_t size = 0;
    uint32_t video_size = 0;
    uint32_t video_frames = 8;
    uint32_t grid_unit = 1;
    uint32_t dim = 0;
    uint32_t last_hint = 0;
    bool variable_size = false;
    bool native_video = false;
    media::ResizeMode mode = media::ResizeMode::Squash;
    std::string resize_mode_str;
    std::wstring device;

    wil::unique_handle job;
    wil::unique_process_information proc;
    wil::unique_handle pipe;
    wil::unique_event_nothrow ov_event;
    wil::unique_event_nothrow cancel_event;
    mutable std::mutex proc_mu;
    bool cancelled = false;
    wil::unique_handle shm;
    void* shm_view = nullptr;
    size_t shm_bytes = 0;
    uint32_t shm_gen = 0;
    std::string shm_name;
    std::string read_buf;
    std::string write_buf;
    glz::context json_ctx;

    PyVision() noexcept {
        cancel_event.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    }
    PyVision(const PyVision&) = delete;
    PyVision& operator=(const PyVision&) = delete;
    PyVision(PyVision&&) = delete;
    PyVision& operator=(PyVision&&) = delete;

    ~PyVision() {
        cancel();
        unmap_shm();
    }

    void cancel() noexcept {
        if (cancel_event) SetEvent(cancel_event.get());
        const std::scoped_lock lk{proc_mu};
        cancelled = true;
        if (job) {
            TerminateJobObject(job.get(), 0);
        } else if (proc.hProcess) {
            TerminateProcess(proc.hProcess, 0);
        }
    }

    [[nodiscard]] bool is_cancelled() const noexcept {
        const std::scoped_lock lk{proc_mu};
        return cancelled;
    }

    void unmap_shm() noexcept {
        if (shm_view) {
            UnmapViewOfFile(shm_view);
            shm_view = nullptr;
        }
        shm.reset();
        shm_bytes = 0;
    }

    void start(const VenvInfo& venv, const Settings& settings) {
        if (is_cancelled()) throw std::runtime_error("Vision load cancelled");
        std::error_code ec;
        if (!venv.exists || !fs::exists(venv.python_exe, ec)) {
            throw std::runtime_error("Python environment not found");
        }
        const fs::path worker_script = exe_dir() / L"python" / L"usyseek_vision.py";
        if (!fs::exists(worker_script, ec)) {
            throw std::runtime_error("usyseek_vision.py not found");
        }

        const DWORD pid = GetCurrentProcessId();
        const std::wstring pipe_name = ulp::str::concat_strings(L"\\\\.\\pipe\\usyseek.vision.", to_fixed_wstr(pid));
        pipe.reset(CreateNamedPipeW(
            pipe_name.c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1, 65536, 65536, 0, nullptr));
        if (!pipe) {
            throw std::runtime_error("Could not create vision IPC pipe");
        }
        ov_event.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!ov_event) {
            throw std::runtime_error("Could not create vision IPC event");
        }
        wil::unique_handle new_job = make_kill_on_close_job();

        std::wstring cmd = concat_wide(
            L"\"", venv.python_exe, L"\" -u \"", worker_script, L"\" --worker \"", pipe_name, L"\"");
        if (!settings.vision_script.empty()) {
            append_to(cmd, L" \"", settings.vision_script, L"\"");
        }

        STARTUPINFOW si{.cb = sizeof(si)};
        si.dwFlags |= STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        wil::unique_process_information pi;
        if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE,
                            CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                            exe_dir().c_str(), &si, &pi)) {
            throw std::runtime_error("Failed to start Python vision worker");
        }
        if (new_job) AssignProcessToJobObject(new_job.get(), pi.hProcess);
        PROCESS_POWER_THROTTLING_STATE throttling{};
        throttling.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        throttling.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        throttling.StateMask = 0; // Disable Windows EcoQoS / Efficiency Mode on worker
        SetProcessInformation(pi.hProcess, ProcessPowerThrottling, &throttling, sizeof(throttling));
        SetPriorityClass(pi.hProcess, ABOVE_NORMAL_PRIORITY_CLASS);
        {
            const std::scoped_lock lk{proc_mu};
            if (cancelled) {
                if (new_job) {
                    TerminateJobObject(new_job.get(), 0);
                } else {
                    TerminateProcess(pi.hProcess, 0);
                }
                throw std::runtime_error("Vision load cancelled");
            }
            job = std::move(new_job);
            proc = std::move(pi);
            ResumeThread(proc.hThread);
        }

        OVERLAPPED ov{};
        ov.hEvent = ov_event.get();
        ResetEvent(ov_event.get());
        if (!ConnectNamedPipe(pipe.get(), &ov)) {
            const DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING) {
                wait_ov(ov, "Python worker exited before connecting");
            } else if (err != ERROR_PIPE_CONNECTED) {
                throw std::runtime_error("Vision pipe connection failed");
            }
        }

        const PyResp r = call(PyLoadReq{
            .cfg = {
                .model_dir = settings.model_dir,
                .model_name = settings.model_name,
                .device = settings.device,
                .dtype = settings.gpu_dtype,
            },
        });
        size = r.info.size;
        video_size = r.info.video_size > 0 ? r.info.video_size : r.info.size;
        video_frames = r.info.video_frames > 0 ? r.info.video_frames : 8u;
        grid_unit = std::max(1u, r.info.grid_unit);
        dim = r.info.dim;
        resize_mode_str = r.info.resize_mode;
        mode = media::parse_resize_mode(r.info.resize_mode);
        variable_size = r.info.variable_size || mode == media::ResizeMode::KeepRatio;
        native_video = r.info.native_video;
        if (!r.info.dtype.empty()) {
            overwrite_to(device, r.info.device, L" · ", r.info.backend, L" · ", r.info.dtype);
        } else {
            overwrite_to(device, r.info.device, L" · ", r.info.backend);
        }
        if (r.info.fallback_cpu) {
            push_notification_to_disk(
                "warning", "Compute", "GPU unavailable — indexing on CPU",
                "Device is set to GPU (ROCm / CUDA), but torch.cuda.is_available() is false. Check your PyTorch build or drivers in Settings.",
                "gpu-cpu-fallback", true);
        }
    }

    void export_text(const std::string& model_dir, const std::string& model_name) {
        (void)call(PyExportReq{.model_dir = model_dir, .model_name = model_name});
    }

    uint32_t suggest_batch(uint32_t limit = 128) {
        return call(PySuggestReq{.limit = limit}).batch;
    }

    uint32_t benchmark_batch(uint32_t limit = 128) {
        return call(PyBenchmarkReq{.limit = limit}).batch;
    }

    uint8_t* prepare_shm_bytes(size_t in_bytes, size_t out_rows) {
        const size_t out_bytes = out_rows * dim * sizeof(float);
        const auto needed = std::max<size_t>({65536, in_bytes, out_bytes});
        if (needed > shm_bytes || !shm_view) {
            const size_t prev_bytes = shm_bytes;
            unmap_shm();
            const size_t min_alloc = static_cast<size_t>(std::max<size_t>(out_rows, 128)) * size * size * 3;
            const size_t alloc = std::max({needed, min_alloc, prev_bytes * 2});
            shm_name = ulp::str::concat_strings("Local\\usyseek.vision.shm.", to_fixed_str(GetCurrentProcessId()), ".", to_fixed_str(++shm_gen));
            shm.reset(CreateFileMappingA(
                INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                static_cast<DWORD>(alloc >> 32u), static_cast<DWORD>(alloc & 0xFFFFFFFFu),
                shm_name.c_str()));
            if (!shm) throw std::runtime_error("Shared memory allocation failed");
            shm_view = MapViewOfFile(shm.get(), FILE_MAP_ALL_ACCESS, 0, 0, alloc);
            if (!shm_view) {
                shm.reset();
                throw std::runtime_error("Shared memory map failed");
            }
            shm_bytes = alloc;
        }
        return static_cast<uint8_t*>(shm_view);
    }

    uint8_t* prepare_shm(size_t frames) {
        return prepare_shm_bytes(frames * size * size * 3, frames);
    }

    const float* embed(size_t frames) {
        const PyResp r = call(PyEmbedReq{
            .shm = shm_name,
            .shm_bytes = shm_bytes,
            .frames = static_cast<uint32_t>(frames),
        });
        last_hint = r.hint;
        return static_cast<const float*>(shm_view);
    }

    const float* embed_items(std::vector<PyEmbedItem> items) {
        const PyResp r = call(PyEmbedItemsReq{
            .shm = shm_name,
            .shm_bytes = shm_bytes,
            .items = std::move(items),
        });
        last_hint = r.hint;
        return static_cast<const float*>(shm_view);
    }

private:
    DWORD wait_ov(OVERLAPPED& ov, const char* crash_msg) {
        std::array<HANDLE, 4> handles{ov_event.get(), proc.hProcess, nullptr, nullptr};
        DWORD count = 2;
        if (cancel_event) {
            handles[2] = cancel_event.get();
            count = 3;
        }
        if (const HANDLE stop = runtime().stop) {
            handles[count] = stop;
            ++count;
        }
        const DWORD w = WaitForMultipleObjects(count, handles.data(), FALSE, INFINITE);
        if (w != WAIT_OBJECT_0) {
            CancelIoEx(pipe.get(), &ov);
            DWORD dummy = 0;
            GetOverlappedResult(pipe.get(), &ov, &dummy, TRUE);
            if (stopping()) throw std::runtime_error("Indexing stopped");
            if (cancel_event && WaitForSingleObject(cancel_event.get(), 0) == WAIT_OBJECT_0) throw std::runtime_error("Vision load cancelled");
            throw std::runtime_error(crash_msg);
        }
        DWORD bytes = 0;
        if (!GetOverlappedResult(pipe.get(), &ov, &bytes, FALSE)) {
            throw std::runtime_error(crash_msg);
        }
        return bytes;
    }

    template <typename Req>
    PyResp call(const Req& req) {
        if (is_cancelled()) throw std::runtime_error("Vision load cancelled");
        write_buf.clear();
        (void)glz::write<glz::opts{}>(req, write_buf, json_ctx);
        write_buf.push_back('\n');

        size_t written = 0;
        while (written < write_buf.size()) {
            OVERLAPPED ov{};
            ov.hEvent = ov_event.get();
            ResetEvent(ov_event.get());
            DWORD n = 0;
            if (!WriteFile(pipe.get(), write_buf.data() + written, static_cast<DWORD>(write_buf.size() - written), &n, &ov)) {
                if (GetLastError() != ERROR_IO_PENDING) throw std::runtime_error("Pipe write failed");
                n = wait_ov(ov, "Python worker terminated unexpectedly");
            }
            written += n;
        }

        for (;;) {
            if (const auto nl = read_buf.find('\n'); nl != std::string::npos) {
                PyResp resp{};
                const auto parse_err = glz::read<JSON_READ>(resp, std::string_view{read_buf.data(), nl}, json_ctx);
                read_buf.erase(0, nl + 1);
                if (parse_err) {
                    throw std::runtime_error("Invalid response from Python worker");
                }
                if (!resp.ok) {
                    throw std::runtime_error(resp.error.empty() ? "Python worker error" : resp.error);
                }
                return resp;
            }
            std::array<char, 4096> chunk; // NOLINT(cppcoreguidelines-pro-type-member-init)
            OVERLAPPED ov{};
            ov.hEvent = ov_event.get();
            ResetEvent(ov_event.get());
            DWORD n = 0;
            if (!ReadFile(pipe.get(), chunk.data(), static_cast<DWORD>(chunk.size()), &n, &ov)) {
                if (GetLastError() != ERROR_IO_PENDING) throw std::runtime_error("Python worker closed pipe");
                n = wait_ov(ov, "Python worker terminated unexpectedly");
            }
            if (n == 0) throw std::runtime_error("Python worker closed pipe");
            read_buf.append(chunk.data(), n);
        }
    }
};

std::wstring py_error_text(const std::exception& e) {
    std::string s = e.what();
    if (const auto nl = s.find_last_of('\n', s.size() > 1 ? s.size() - 2 : 0); nl != std::string::npos && s.size() > 300) s = s.substr(nl + 1);
    return to_wide(s.substr(0, 250));
}

int export_text_only(const Settings& settings) {
    const fs::path model_dir = to_wide(settings.model_dir);
    const fs::path ort_path = model_dir / concat_wide(settings.model_name, L"-text.ort");
    std::error_code ec;
    if (fs::exists(ort_path, ec)) return 0;

    const fs::path onnx_path = model_dir / concat_wide(settings.model_name, L"-text.onnx");
    if (!fs::exists(onnx_path, ec)) {
        const VenvInfo venv = read_venv(to_wide(settings.venv_dir));
        if (!venv.exists || !fs::exists(venv.python_exe, ec)) return 1;

        const fs::path script = settings.vision_script.empty() ? exe_dir() / L"python" / L"usyseek_vision.py" : fs::path{to_wide(settings.vision_script)};
        if (!fs::exists(script, ec)) return 1;

        std::wstring cmd = concat_wide(
            L"\"", venv.python_exe, L"\" -u \"", script,
            L"\" --export-text \"", settings.model_dir, L"\" \"", settings.model_name, L"\"");
        const wil::unique_handle job = make_kill_on_close_job();
        STARTUPINFOW si{.cb = sizeof(si)};
        si.dwFlags |= STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        wil::unique_process_information pi;
        if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, exe_dir().c_str(), &si, &pi)) {
            return 1;
        }
        if (job) AssignProcessToJobObject(job.get(), pi.hProcess);
        ResumeThread(pi.hThread);
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        if (code != 0) return static_cast<int>(code);
    }

    try {
        optimize_onnx_to_ort(onnx_path, ort_path);
        return 0;
    } catch (const std::exception& e) {
        std::println("optimize_onnx_to_ort failed: {}", e.what());
        return 1;
    }
}

int run_indexer(const Settings& settings) {
    auto& pr = runtime().progress;
    const std::string coll = settings.model_name;
    const Scope scope{settings};

    // --- Database (indexer takes priority over the UI's embedded Qdrant Edge handle)
    pr.phase(Phase::Starting, L"Opening database");
    NamedMutexLock db_lock;
    (void)db_lock.try_lock(INDEXER_DB_MUTEX, 1000);
    wil::unique_event_nothrow db_want{CreateEventW(nullptr, TRUE, FALSE, INDEXER_DB_WANT_EVENT)};
    if (db_want) SetEvent(db_want.get());
    if (HWND ui = FindWindowW(PILL_CLASS, nullptr)) PostMessageW(ui, msg_indexer_changed(), 1, 0);

    Db db;
    bool db_modified = false;
    const auto finish_db = [&](bool run_optimize) {
        if (db_modified && run_optimize && !stopping()) {
            pr.phase(Phase::Cleaning, L"Optimizing database");
            std::string opt_err;
            if (!db.optimize(coll, &opt_err)) {
                std::println("optimize failed: {}", opt_err);
                push_notification_to_disk("warning", "Database", "Failed to optimize database",
                    opt_err, "indexer-optimize");
            }
            db_modified = false;
        }
        std::string close_err;
        if (!db.close(&close_err) && !close_err.empty()) {
            std::println("database close failed: {}", close_err);
            push_notification_to_disk("warning", "Database", "Failed to flush database",
                close_err, "indexer-flush");
        }
    };
    const auto db_cleanup = wil::scope_exit([&] {
        std::string close_err;
        if (!db.close(&close_err) && !close_err.empty()) {
            std::println("database close warning: {}", close_err);
        }
        db_lock.release();
        if (db_want && !is_named_mutex_held(LAUNCHER_DB_WANT_MUTEX)) ResetEvent(db_want.get());
        if (HWND ui = FindWindowW(PILL_CLASS, nullptr)) PostMessageW(ui, msg_indexer_changed(), 0, 0);
    });

    std::string err;
    if (!db.open(edge_data_dir(), &err)) {
        pr.phase(Phase::Error, to_wide(err));
        return 1;
    }

    if (!scope.whole_pc && scope.includes.empty()) {
        push_notification_to_disk("warning", "Scanner", "No included folders configured",
            "Indexing is set to Specific Folders but no folders are included. Add folders in Settings -> Indexing Scope or enable Whole PC.",
            "indexer-empty-scope");
    }

    // --- Scan & load the Python vision tower concurrently; cancel the model load if nothing needs indexing
    std::vector<FileEntry> files;
    std::wstring scan_error;
    std::jthread scanner([&] {
        const ulp::win::COMWrapper<false> com{static_cast<DWORD>(COINIT_MULTITHREADED)};
        EverythingSession ev;
        const bool unc_only = !scope.whole_pc && !scope.includes.empty() && scope.drives().empty();
        if (runtime().no_everything) {
            scan_error = L"disabled";
        } else if (unc_only) {
            scan_error = L"Non-drive / network path";
        } else if (ev.open(scope, scan_error)) {
            if (!stopping()) files = ev.query(scope, scan_error);
            return;
        }
        if (scope.whole_pc) return;
        // Specific folders can still be walked directly when Everything is unavailable
        wlog(L"Everything unavailable ({}), walking included folders\n", scan_error);
        if (!runtime().no_everything) {
            push_notification_to_disk("warning", "Scanner", "Using slower directory walk",
                concat_utf8("Everything index was not used (", scan_error, "). Walking included folders directly."),
                "indexer-scan-fallback");
        }
        scan_error.clear();
        files = walk_dirs(scope);
    });

    const VenvInfo venv = read_venv(to_wide(settings.venv_dir));
    PyVision vision;
    struct VisionLoader {
        PyVision& vision;
        std::atomic<bool> done{false};
        std::string error;
        std::wstring error_msg;
        std::jthread thread;

        VisionLoader(PyVision& v, const VenvInfo& env, const Settings& s)
            : vision{v}, thread{[this, &env, &s] {
                  try {
                      vision.start(env, s);
                  } catch (const std::exception& e) {
                      error = e.what();
                      error_msg = py_error_text(e);
                  }
                  done.store(true, std::memory_order_release);
              }} {}
        VisionLoader(const VisionLoader&) = delete;
        VisionLoader& operator=(const VisionLoader&) = delete;
        VisionLoader(VisionLoader&&) = delete;
        VisionLoader& operator=(VisionLoader&&) = delete;

        ~VisionLoader() { cancel_and_join(); }

        void cancel_and_join() {
            if (thread.joinable()) {
                vision.cancel();
                thread.join();
            }
        }
    } loader{vision, venv, settings};

    // Check collection existence without dims; wait briefly if the UI is releasing its EdgeShard lock.
    Db::CollectionStatus coll_status = Db::CollectionStatus::Error;
    const auto start_wait = std::chrono::steady_clock::now();
    const auto lock_deadline = start_wait + std::chrono::seconds(15);
    const auto corrupt_deadline = start_wait + std::chrono::seconds(2);
    for (;;) {
        err.clear();
        coll_status = db.ensure_collection_status(coll, 0, &err);
        if (coll_status != Db::CollectionStatus::Error || stopping()) break;
        const auto now = std::chrono::steady_clock::now();
        const auto deadline = is_db_lock_error(err) ? lock_deadline : corrupt_deadline;
        if (now >= deadline) break;
        Sleep(50);
    }
    if (stopping()) {
        loader.cancel_and_join();
        pr.phase(Phase::Stopped);
        return 2;
    }
    bool collection_exists = (coll_status == Db::CollectionStatus::Ready);
    if (coll_status == Db::CollectionStatus::Error) {
        // Never wipe the user's collection when another process still holds the file lock.
        if (is_db_lock_error(err)) {
            loader.cancel_and_join();
            pr.phase(Phase::Error, concat_wide(L"Database is in use by another process: ", err));
            return 1;
        }
        std::string drop_err;
        if (db.drop_collection(coll, &drop_err)) {
            push_notification_to_disk(
                "warning", "Database", "Database cleared — re-indexing required",
                ulp::str::concat_strings("Could not load the Qdrant Edge index for '", coll, "' (", err,
                "), so it was cleared and is being rebuilt. Your manual tags are preserved."),
                "db-cleared");
            collection_exists = false;
        } else {
            loader.cancel_and_join();
            pr.phase(Phase::Error, to_wide(err));
            return 1;
        }
    }

    pr.phase(Phase::Scanning);
    scanner.join();
    if (stopping()) {
        loader.cancel_and_join();
        pr.phase(Phase::Stopped);
        return 2;
    }
    if (!scan_error.empty()) {
        loader.cancel_and_join();
        pr.phase(Phase::Error, scan_error);
        return 1;
    }

    // --- Compare against the database (copy tags from tags.db and sync unchanged entries)
    pr.phase(Phase::Comparing);
    TagStore tag_store;
    std::string tag_err;
    const bool tag_store_ok = tag_store.open(tags_db_path(), &tag_err);
    std::unordered_map<uint64_t, TaggedFileEntry> tag_map;
    if (!tag_store_ok) {
        push_notification_to_disk("warning", "Tags", "Could not open tags.db",
            tag_err, "indexer-tags-db");
    } else {
        std::string bf_err;
        if (!backfill_all_collections(db, tag_store, &bf_err)) {
            push_notification_to_disk("warning", "Tags", "Tag backfill from existing collections incomplete",
                bf_err, "indexer-tags-backfill");
        }
        if (auto loaded = tag_store.load_all(&bf_err)) {
            tag_map = std::move(*loaded);
        } else {
            push_notification_to_disk("warning", "Tags", "Could not read tags.db",
                bf_err, "indexer-tags-read");
        }
    }

    uint64_t already_embedded = 0;
    FailureCache failures{coll};
    std::vector<size_t> todo;
    std::unordered_set<uint64_t> found_ids;
    std::vector<std::pair<uint64_t, std::vector<std::string>>> qdrant_tag_updates;
    static const std::vector<std::string> empty_tags;
    found_ids.reserve(files.size());
    if (collection_exists) {
        static constexpr std::array<std::string_view, 3> retrieve_fields = {"m", "s", "t"};
        constexpr size_t CHUNK = 1024;
        std::vector<uint64_t> ids;
        ids.reserve(CHUNK);
        std::unordered_map<uint64_t, MediaPayload> existing;
        existing.reserve(CHUNK);
        bool retrieve_warned = false;
        for (size_t i = 0; i < files.size() && !stopping(); i += CHUNK) {
            const size_t end = std::min(files.size(), i + CHUNK);
            ids.clear();
            for (size_t j = i; j < end; ++j) {
                ids.push_back(files[j].id);
                found_ids.insert(files[j].id);
            }
            existing.clear();
            std::string ret_err;
            if (auto pts = db.retrieve(coll, ids, retrieve_fields, &ret_err)) {
                for (auto& p : pts->points) existing.emplace(p.id, std::move(p.p));
            } else if (!stopping() && !retrieve_warned) {
                retrieve_warned = true;
                push_notification_to_disk("warning", "Database", "Could not read existing metadata from Qdrant",
                    ulp::str::concat_strings(ret_err, " (Some unchanged files may be re-embedded.)"), "indexer-retrieve");
            }
            for (size_t j = i; j < end; ++j) {
                auto& f = files[j];
                const auto it = existing.find(f.id);
                if (it != existing.end()) {
                    if (it->second.m == f.mtime && it->second.s == f.size) {
                        ++already_embedded;
                        failures.remove(f.id);
                        if (tag_store_ok) {
                            const auto tit = tag_map.find(f.id);
                            const std::vector<std::string>& desired = tit != tag_map.end() ? tit->second.tags : empty_tags;
                            if (!same_tag_set(it->second.t, desired)) {
                                qdrant_tag_updates.emplace_back(f.id, desired);
                            }
                        }
                        continue;
                    }
                    if (tag_store_ok) {
                        if (const auto tit = tag_map.find(f.id); tit != tag_map.end()) f.tags = tit->second.tags;
                    } else {
                        f.tags = std::move(it->second.t);
                    }
                } else if (tag_store_ok) {
                    if (const auto tit = tag_map.find(f.id); tit != tag_map.end()) f.tags = tit->second.tags;
                }
                if (failures.known(f)) {
                    ++pr.d.failed;
                    continue;
                }
                todo.push_back(j);
            }
            pr.publish();
        }
        if (!qdrant_tag_updates.empty() && !stopping()) {
            std::string sync_err;
            bool sync_warned = false;
            for (const auto& [pid, ptags] : qdrant_tag_updates) {
                if (stopping()) break;
                std::string e;
                if (db.set_tags(coll, std::span{&pid, 1}, ptags, &e)) {
                    db_modified = true;
                } else if (!sync_warned) {
                    sync_warned = true;
                    sync_err = std::move(e);
                }
            }
            if (sync_warned) {
                push_notification_to_disk("warning", "Tags", "Some tags could not be synced to Qdrant",
                    sync_err, "indexer-tags-sync");
            }
        }
    } else {
        for (size_t j = 0; j < files.size() && !stopping(); ++j) {
            found_ids.insert(files[j].id);
            if (tag_store_ok) {
                if (const auto tit = tag_map.find(files[j].id); tit != tag_map.end()) {
                    files[j].tags = tit->second.tags;
                }
            }
            if (failures.known(files[j])) {
                ++pr.d.failed;
                continue;
            }
            todo.push_back(j);
        }
    }
    pr.d.found = files.size();
    pr.d.embedded = already_embedded;
    if (stopping()) {
        loader.cancel_and_join();
        pr.phase(Phase::Stopped);
        return 2;
    }

    // --- Remove entries for deleted / newly excluded files
    pr.phase(Phase::Cleaning);
    failures.prune(scope);
    if (collection_exists) {
        static constexpr std::array<std::string_view, 1> path_field = {"p"};
        std::optional<uint64_t> cursor;
        std::vector<uint64_t> stale;
        do {
            ScrollRequest req;
            req.limit = 4096;
            req.offset = cursor;
            req.fields = path_field;
            std::string scroll_err;
            auto page = db.scroll(coll, req, &scroll_err);
            if (!page) {
                if (!stopping()) {
                    push_notification_to_disk("warning", "Database", "Stale entry cleanup incomplete",
                        scroll_err, "indexer-scroll");
                }
                break;
            }
            for (const auto& p : page->points) {
                if (found_ids.contains(p.id)) continue;
                const std::wstring path = to_wide(p.p.p);
                if (!scope.in_scope(path) || GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) stale.push_back(p.id);
            }
            cursor = page->next;
        } while (cursor && !stopping());
        if (!stale.empty()) {
            wlog(L"Removing {} stale entries\n", stale.size());
            std::string rm_err;
            if (!db.remove(coll, stale, &rm_err)) {
                push_notification_to_disk("warning", "Database", "Failed to remove stale database entries",
                    rm_err, "indexer-remove-stale");
            } else {
                db_modified = true;
            }
        }
    }
    if (tag_store_ok && !stopping()) {
        std::vector<uint64_t> excluded_tags;
        for (const auto& [id, entry] : tag_map) {
            if (scope.excluded(to_wide(entry.path))) excluded_tags.push_back(id);
        }
        if (!excluded_tags.empty()) {
            wlog(L"Pruning {} excluded tag entries from tags.db\n", excluded_tags.size());
            std::string prune_err;
            if (!tag_store.remove_ids(excluded_tags, &prune_err)) {
                push_notification_to_disk("warning", "Tags", "Failed to prune excluded tags from tags.db",
                    prune_err, "indexer-tags-prune");
            }
        }
    }

    // Images first (fast), then videos; path order keeps directory reads sequential
    std::ranges::stable_sort(todo, [&](size_t a, size_t b) {
        if (files[a].kind != files[b].kind) return files[a].kind < files[b].kind;
        return a < b;
    });
    pr.d.todo = todo.size();

    const fs::path model_dir_path = to_wide(settings.model_dir);
    const fs::path ort = model_dir_path / concat_wide(settings.model_name, L"-text.ort");
    const fs::path onnx = model_dir_path / concat_wide(settings.model_name, L"-text.onnx");
    std::error_code ort_ec;
    if (todo.empty() || stopping()) {
        std::string export_err;
        if (!stopping() && !fs::exists(ort, ort_ec)) {
            if (fs::exists(onnx, ort_ec)) {
                loader.cancel_and_join();
                pr.phase(Phase::LoadingModel, L"Optimizing text model");
                try {
                    optimize_onnx_to_ort(onnx, ort);
                } catch (const std::exception& e) {
                    if (!stopping()) {
                        export_err = e.what();
                        std::println("optimize_onnx_to_ort failed: {}", e.what());
                    }
                }
            } else if (loader.done.load(std::memory_order_acquire) && loader.error.empty()) {
                loader.thread.join();
                pr.phase(Phase::LoadingModel, L"Exporting text model");
                try {
                    vision.export_text(settings.model_dir, settings.model_name);
                    if (!stopping()) {
                        pr.phase(Phase::LoadingModel, L"Optimizing text model");
                        optimize_onnx_to_ort(onnx, ort);
                    }
                } catch (const std::exception& e) {
                    if (!stopping()) {
                        export_err = e.what();
                        std::println("export_text failed: {}", e.what());
                    }
                }
            } else {
                loader.cancel_and_join();
                pr.phase(Phase::LoadingModel, L"Exporting text model");
                if (export_text_only(settings) != 0 && !stopping()) {
                    export_err = "Failed to export text model";
                }
            }
        } else {
            loader.cancel_and_join();
        }
        failures.save();
        finish_db(!stopping());
        const bool saved = update_index_state(settings.model_name, [&](IndexState& st) {
            st.last_index_unix = unix_now();
            st.last_index_found = files.size();
            st.last_index_embedded = pr.d.embedded;
            st.last_error = export_err;
        });
        if (!saved) {
            push_notification_to_disk("warning", "Indexer", "Failed to save state.json",
                win32_error_utf8(), "indexer-save-state");
        }
        if (!export_err.empty()) {
            pr.phase(Phase::Error, to_wide(export_err));
            return 1;
        }
        pr.phase(stopping() ? Phase::Stopped : Phase::Done);
        return stopping() ? 2 : 0;
    }

    // --- Wait for the background vision model load (or surface any load error)
    if (!loader.done.load(std::memory_order_acquire)) {
        pr.phase(Phase::LoadingModel, to_wide(settings.model_name));
    }
    loader.thread.join();
    if (stopping()) {
        pr.phase(Phase::Stopped);
        return 2;
    }
    if (!loader.error.empty()) {
        pr.phase(Phase::Error, loader.error_msg);
        std::println("{}", loader.error);
        return 1;
    }
    copy_wstr(pr.d.device, vision.device);

    if (!fs::exists(ort, ort_ec)) {
        try {
            if (!fs::exists(onnx, ort_ec)) {
                pr.phase(Phase::LoadingModel, L"Exporting text model");
                vision.export_text(settings.model_dir, settings.model_name);
            }
            if (stopping()) return 2;
            pr.phase(Phase::LoadingModel, L"Optimizing text model");
            optimize_onnx_to_ort(onnx, ort);
        } catch (const std::exception& e) {
            if (stopping()) return 2;
            pr.phase(Phase::Error, py_error_text(e));
            std::println("{}", e.what());
            return 1;
        }
    }

    if (!collection_exists) {
        if (!db.ensure_collection(coll, vision.dim, &err)) {
            pr.phase(Phase::Error, to_wide(err));
            return 1;
        }
        if (tag_store_ok) (void)tag_store.mark_collection_backfilled(coll);
    }

    // --- Batch size
    uint32_t batch = settings.batch_size;
    const bool auto_batch = batch == 0;
    const std::string auto_batch_key = concat_utf8(
        settings.model_name, "|", vision.device, "|", to_fixed_str(vision.size), "|", vision.resize_mode_str);
    if (auto_batch) {
        const auto cached = load_index_state(settings.model_name);
        if (cached.auto_batch > 0 && cached.auto_batch_key == auto_batch_key) {
            batch = cached.auto_batch;
        } else {
            try {
                batch = vision.benchmark_batch(128);
            } catch (const std::exception& e) {
                std::println("benchmark_batch failed: {}", e.what());
                push_notification_to_disk("warning", "Indexer", "Auto-batch benchmark failed",
                    ulp::str::concat_strings("Using fallback batch size 16: ", e.what()), "indexer-autobatch");
                batch = 16;
            }
            const bool saved = update_index_state(settings.model_name, [&](IndexState& st) {
                st.auto_batch = batch;
                st.auto_batch_key = auto_batch_key;
            });
            if (!saved) {
                push_notification_to_disk("warning", "Indexer", "Failed to save state.json",
                    win32_error_utf8(), "indexer-save-state");
            }
        }
    }
    batch = std::max(1u, batch);
    pr.d.batch = batch;
    wlog(L"Batch size {}, {} files to embed\n", batch, todo.size());

    if (db_modified && !stopping()) {
        std::string flush_err;
        if (!db.flush(coll, &flush_err)) {
            std::println("pre-embedding database flush failed: {}", flush_err);
        }
    }

    // --- Decode workers
    pr.phase(Phase::Embedding);
    const uint32_t video_frames = vision.video_frames;
    const uint32_t hw = std::max(2u, std::thread::hardware_concurrency());
    const uint32_t workers = settings.decode_threads ? settings.decode_threads : std::clamp(hw - 2, 2u, 16u);
    BoundedQueue<DecodedItem> queue{(static_cast<size_t>(batch) * 2) + workers};
    std::atomic<size_t> next{0};
    std::atomic<uint32_t> alive{workers};
    std::vector<std::jthread> pool;
    pool.reserve(workers);
    // Declared after `pool` so stack unwinding always closes `queue` before `pool`'s jthreads join.
    const auto close_queue = wil::scope_exit([&] { queue.close(); });
    for (uint32_t w = 0; w < workers; ++w) {
        pool.emplace_back([&] {
            const ulp::win::COMWrapper<false> com{COINIT_MULTITHREADED};
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            media::Decoder dec{vision.size, vision.mode, vision.grid_unit, vision.video_size};
            for (;;) {
                const size_t i = next.fetch_add(1);
                if (i >= todo.size() || stopping()) break;
                const FileEntry& f = files[todo[i]];
                DecodedItem item{.index = todo[i]};
                try {
                    item.data = f.kind == 0 ? dec.image(f.path, video_frames, &item.reason)
                                            : dec.video(f.path, video_frames, &item.reason);
                } catch (const std::exception& e) {
                    // Leave item.data empty so the file is counted as failed and remembered not to be retried.
                    item.data.reset();
                    item.reason = to_wide(e.what());
                } catch (...) {
                    item.data.reset();
                    item.reason = L"Decode exception";
                }
                if (!queue.push(std::move(item))) break;
            }
            if (alive.fetch_sub(1) == 1) queue.close();
        });
    }

    // --- Upload & periodic disk checkpointing (single background thread so the GPU stays busy)
    // Declared before `upload` so `upload`'s destructor joins before destroying these shared targets.
    constexpr size_t UPSERT_BATCH_SIZE = 256;
    constexpr size_t CHECKPOINT_POINTS = 2048;
    constexpr auto CHECKPOINT_INTERVAL = std::chrono::seconds(30);

    struct UploadBatch {
        std::vector<uint64_t> ids;
        std::vector<float> vecs;
        std::vector<MediaPayload> payloads;
        void clear() noexcept {
            ids.clear();
            vecs.clear();
            payloads.clear();
        }
    };
    std::mutex upsert_mx;
    std::string upsert_err;
    uint64_t upsert_failures = 0;
    std::atomic<bool> upsert_any{false};
    std::future<UploadBatch> upload;
    UploadBatch cur_batch;
    UploadBatch spare_batch;
    size_t unflushed_points = 0;
    auto last_disk_flush = std::chrono::steady_clock::now();
    const auto submit_upload = [&](bool wait, bool flush_disk) {
        if (upload.valid()) {
            spare_batch = upload.get();
            spare_batch.clear();
        }
        if (!cur_batch.ids.empty() || flush_disk) {
            upload = std::async(std::launch::async, [&db, &coll, &upsert_mx, &upsert_err, &upsert_failures, &upsert_any,
                                                     batch = std::exchange(cur_batch, std::move(spare_batch)),
                                                     dim = vision.dim, flush_disk] mutable -> UploadBatch {
                if (!batch.ids.empty()) {
                    std::string e;
                    if (db.upsert(coll, batch.ids, batch.vecs, dim, batch.payloads, &e)) {
                        upsert_any.store(true, std::memory_order_relaxed);
                    } else {
                        std::println("upsert failed: {}", e);
                        const std::scoped_lock lk{upsert_mx};
                        ++upsert_failures;
                        if (upsert_err.empty()) upsert_err = std::move(e);
                    }
                }
                if (flush_disk) {
                    std::string e;
                    if (!db.flush(coll, &e)) {
                        std::println("periodic database flush failed: {}", e);
                    }
                }
                return batch;
            });
            spare_batch = {};
        }
        if (wait && upload.valid()) {
            spare_batch = upload.get();
            spare_batch.clear();
        }
    };
    const auto maybe_checkpoint = [&](std::chrono::steady_clock::time_point now) -> bool {
        const size_t total_unflushed = unflushed_points + cur_batch.ids.size();
        if (total_unflushed > 0 &&
            (total_unflushed >= CHECKPOINT_POINTS || (now - last_disk_flush) >= CHECKPOINT_INTERVAL)) {
            submit_upload(false, true);
            unflushed_points = 0;
            last_disk_flush = now;
            failures.save_if_dirty();
            return true;
        }
        return false;
    };

    const size_t frame_bytes = static_cast<size_t>(vision.size) * vision.size * 3;
    const bool use_items_ipc = vision.variable_size || vision.native_video;
    const auto t0 = std::chrono::steady_clock::now();
    uint64_t done_this_run = 0;
    uint64_t failed_this_run = 0;
    std::vector<DecodedItem> pending;
    pending.reserve(batch);
    std::vector<PyEmbedItem> embed_items_req;
    embed_items_req.reserve(batch);
    std::vector<bool> item_single_row;
    item_single_row.reserve(batch);
    std::vector<float> v;

    while (!stopping()) {
        // Gather up to `batch` frames
        size_t frames = 0;
        pending.clear();
        while (frames < batch) {
            DecodedItem item;
            if (!queue.pop(item, std::chrono::milliseconds(50))) {
                if (queue.done() || (!pending.empty() && frames > 0)) break;
                if (stopping()) break;
                pr.publish();
                continue;
            }
            ++pr.d.processed;
            const FileEntry& f = files[item.index];
            pr.set_current(f.path);
            if (!item.data || item.data->frames.empty()) {
                ++pr.d.failed;
                ++failed_this_run;
                failures.add(f, item.reason);
                continue;
            }
            frames += item.data->frames.size();
            pending.push_back(std::move(item));
        }
        if (pending.empty()) {
            if (queue.done()) break;
            maybe_checkpoint(std::chrono::steady_clock::now());
            continue;
        }

        const float* rows = nullptr;
        item_single_row.clear();
        try {
            if (use_items_ipc) {
                embed_items_req.clear();
                size_t total_in_bytes = 0;
                size_t out_rows = 0;
                for (const auto& it : pending) {
                    const FileEntry& f = files[it.index];
                    const auto& fr0 = it.data->frames[0];
                    const bool is_vid = vision.native_video && (f.kind == 1 || it.data->frames.size() > 1);
                    item_single_row.push_back(is_vid);
                    embed_items_req.push_back({
                        .frames = static_cast<uint32_t>(it.data->frames.size()),
                        .width = fr0.width,
                        .height = fr0.height,
                        .video = is_vid,
                    });
                    for (const auto& fr : it.data->frames) total_in_bytes += fr.rgb.size();
                    out_rows += is_vid ? 1u : it.data->frames.size();
                }
                uint8_t* dst = vision.prepare_shm_bytes(total_in_bytes, out_rows);
                for (const auto& it : pending) {
                    for (const auto& fr : it.data->frames) {
                        std::memcpy(dst, fr.rgb.data(), fr.rgb.size());
                        dst += fr.rgb.size();
                    }
                }
                rows = vision.embed_items(embed_items_req);
            } else {
                // Pack directly into shared memory
                uint8_t* dst = vision.prepare_shm(frames);
                for (const auto& it : pending) {
                    for (const auto& fr : it.data->frames) {
                        std::memcpy(dst, fr.rgb.data(), frame_bytes);
                        dst += frame_bytes;
                    }
                }
                rows = vision.embed(frames);
            }
            if (const uint32_t hint = vision.last_hint; hint > 0 && hint < batch) {
                batch = hint;
                pr.d.batch = batch;
                std::println("Reduced batch size to {} after running out of VRAM", batch);
                push_notification_to_disk("warning", "Compute", "Reduced batch size after out-of-VRAM",
                    ulp::str::concat_strings("GPU memory limit reached; batch size automatically lowered to ", to_fixed_str(batch), "."),
                    "indexer-vram");
            }
        } catch (const std::exception& e) {
            if (stopping()) break;
            std::println("embed failed: {}", e.what());
            const std::wstring reason = py_error_text(e);
            pr.set_message(reason);
            push_notification_to_disk("warning", "Compute", "Embedding batch failed",
                e.what(), "indexer-embed");
            for (const auto& it : pending) {
                ++pr.d.failed;
                ++failed_this_run;
                failures.add(files[it.index], reason);
            }
            continue;
        }

        const size_t dim = vision.dim;
        size_t row = 0;
        for (size_t pi = 0; pi < pending.size(); ++pi) {
            const auto& it = pending[pi];
            const size_t n = (use_items_ipc && item_single_row[pi]) ? 1u : it.data->frames.size();
            v.assign(dim, 0.0f);
            for (size_t k = 0; k < n; ++k, ++row) {
                for (size_t c = 0; c < dim; ++c) v[c] += rows[(row * dim) + c];
            }
            if (n > 1) {
                double norm = 0;
                for (const float x : v) norm += static_cast<double>(x) * x;
                const float inv = norm > 0 ? static_cast<float>(1.0 / std::sqrt(norm)) : 1.0f;
                for (float& x : v) x *= inv;
            }
            const FileEntry& f = files[it.index];
            failures.remove(f.id);
            cur_batch.ids.push_back(f.id);
            cur_batch.vecs.insert(cur_batch.vecs.end(), v.begin(), v.end());
            cur_batch.payloads.push_back(make_payload(f, *it.data));
            ++pr.d.embedded;
            ++done_this_run;
        }
        const auto now = std::chrono::steady_clock::now();
        if (!maybe_checkpoint(now) && cur_batch.ids.size() >= UPSERT_BATCH_SIZE) {
            unflushed_points += cur_batch.ids.size();
            submit_upload(false, false);
        }

        const double secs = std::chrono::duration<double>(now - t0).count();
        pr.d.rate = secs > 0.5 ? static_cast<float>(static_cast<double>(done_this_run) / secs) : 0.0f;
        pr.publish();
    }

    const bool was_stopped = stopping();
    if (was_stopped) {
        pr.set_message(L"Stopping indexer…");
        pr.publish();
    }
    queue.close();
    pool.clear();
    submit_upload(true, false);
    if (upsert_any.load(std::memory_order_relaxed)) db_modified = true;
    failures.save();
    finish_db(!was_stopped);

    if (failed_this_run > 0) {
        push_notification_to_disk("warning", "Indexer",
            ulp::str::concat_strings(to_fixed_str(failed_this_run), failed_this_run == 1 ? " file failed to index" : " files failed to index"),
            "Skipped files were recorded in the failed list. Check Settings -> Embeddings & Progress or use Retry Failed after fixing.",
            "indexer-file-failures");
    }

    if (upsert_failures > 0) {
        const std::string detail = ulp::str::concat_strings("Failed ", to_fixed_str(upsert_failures), " batch upload(s) to Qdrant: ", upsert_err);
        push_notification_to_disk("error", "Database", "Failed to store embeddings in Qdrant",
            detail, "indexer-upsert");
        if (!was_stopped) {
            pr.phase(Phase::Error, to_wide(detail));
            return 1;
        }
    }

    const bool saved = update_index_state(settings.model_name, [&](IndexState& st) {
        st.last_index_unix = unix_now();
        st.last_index_found = files.size();
        st.last_index_embedded = pr.d.embedded;
        st.last_error.clear();
        if (auto_batch && batch < st.auto_batch) st.auto_batch = batch;
    });
    if (!saved) {
        push_notification_to_disk("warning", "Indexer", "Failed to save state.json",
            win32_error_utf8(), "indexer-save-state");
    }
    pr.phase(was_stopped ? Phase::Stopped : Phase::Done);
    return was_stopped ? 2 : 0;
}

} // namespace

int wmain(int argc, wchar_t* const* argv) {
    SetConsoleOutputCP(CP_UTF8);
    setvbuf(stdout, nullptr, _IONBF, 0);

    std::vector<std::wstring_view> cli_args;
    if (argc > 1) {
        cli_args.reserve(static_cast<size_t>(argc - 1));
        for (int i = 1; i < argc; ++i) {
            cli_args.emplace_back(argv[i]);
        }
    }
    const IndexerCliOptions cli = parse_indexer_cli_args(cli_args);
    if (cli.show_help) {
        std::print("{}", to_utf8(format_indexer_cli_help(APP_VERSION)));
        return 0;
    }
    if (cli.show_version) {
        std::print("{}", to_utf8(format_indexer_cli_version(APP_VERSION)));
        return 0;
    }
    if (!cli.error.empty()) {
        std::print(stderr, "{}\nRun 'usyseek-indexer --help' for usage.\n", to_utf8(cli.error));
        return 2;
    }

    auto& rt = runtime();
    rt.no_everything = cli.no_everything;
    if (cli.export_only) {
        return export_text_only(load_settings());
    }
    PROCESS_POWER_THROTTLING_STATE throttling{};
    throttling.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    throttling.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    throttling.StateMask = 0;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttling, sizeof(throttling));
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
    const ulp::win::COMWrapper<false> com{static_cast<DWORD>(COINIT_MULTITHREADED)};
    struct MfScope {
        HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
        MfScope() = default;
        MfScope(const MfScope&) = delete;
        MfScope& operator=(const MfScope&) = delete;
        MfScope(MfScope&&) = delete;
        MfScope& operator=(MfScope&&) = delete;
        ~MfScope() {
            if (SUCCEEDED(hr)) MFShutdown();
        }
    };
    const MfScope mf;

    // Only one indexer at a time (acquire via WaitForSingleObject so concurrent probes cannot cause false ERROR_ALREADY_EXISTS).
    NamedMutexLock single;
    if (!single.try_lock(INDEXER_MUTEX, 100)) return 3;

    rt.progress.block = StatusBlock::create();
    if (!rt.progress.block) {
        push_notification_to_disk("warning", "Indexer", "Progress shared memory unavailable",
            ulp::str::concat_strings("Live indexing progress cannot be shown in Settings (", win32_error_utf8(), ")."), "indexer-shm");
    }
    rt.progress.d.pid = GetCurrentProcessId();
    rt.progress.d.started_unix = unix_now();
    wil::unique_event_nothrow stop{OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, INDEXER_STOP_EVENT)};
    if (!stop) stop.reset(CreateEventW(nullptr, TRUE, FALSE, INDEXER_STOP_EVENT));
    rt.stop = stop.get();

    const Settings settings = load_settings();
    int code = 1;
    try {
        code = run_indexer(settings);
    } catch (const std::exception& e) {
        rt.progress.phase(Phase::Error, to_wide(e.what()));
    }
    if (rt.progress.d.phase == Phase::Error) {
        const std::string err_utf8 = to_utf8(rt.progress.d.message.data());
        push_notification_to_disk("error", "Indexer", "Indexing failed",
            err_utf8.empty() ? std::string{"Indexer stopped with an error."} : err_utf8, "indexer-error");
        const bool saved = update_index_state(settings.model_name, [&](IndexState& st) {
            st.last_error = err_utf8;
        });
        if (!saved) {
            push_notification_to_disk("warning", "Indexer", "Failed to save state.json",
                win32_error_utf8(), "indexer-save-state");
        }
    }
    // Keep the final status readable briefly on normal completion/error; exit immediately when stopped.
    if (!stopping() && code != 2) Sleep(400);
    return code;
}
