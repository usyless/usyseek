#pragma once

#include <onnxruntime_cxx_api.h>
#include <onnxruntime_session_options_config_keys.h>

#include <usylibpp/strings.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>

namespace usyseek {

namespace detail {

struct ScopedTempDir {
    std::filesystem::path path;
    ScopedTempDir() = default;
    explicit ScopedTempDir(std::filesystem::path p) : path(std::move(p)) {}
    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;
    ScopedTempDir(ScopedTempDir&&) = delete;
    ScopedTempDir& operator=(ScopedTempDir&&) = delete;
    ~ScopedTempDir() {
        if (!path.empty()) {
            try {
                std::error_code ec;
                std::filesystem::remove_all(path, ec);
            } catch (...) {
                path.clear(); // best-effort temp directory cleanup
            }
        }
    }
};

} // namespace detail

/// Configures ONNX Runtime session options for loading an optimized `.ort` text model on CPU.
[[nodiscard]] inline Ort::SessionOptions make_text_session_options() {
    Ort::SessionOptions so;
    so.SetIntraOpNumThreads(static_cast<int>(std::clamp(std::thread::hardware_concurrency() / 2, 1u, 8u)));
    so.SetInterOpNumThreads(1);
    so.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
    so.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
    so.DisableCpuMemArena();
    so.AddConfigEntry(kOrtSessionOptionsConfigLoadModelFormat, "ORT");
    so.AddConfigEntry(kOrtSessionOptionsEnableParallelPrepack, "1");
    return so;
}

/// Compiles `onnx_path` into a CPU-optimized single-file `.ort` model at `ort_path` using the
/// bundled ONNX Runtime, publishing atomically and optionally removing the source `.onnx` files.
inline void optimize_onnx_to_ort(
    const Ort::Env& env,
    const std::filesystem::path& onnx_path,
    const std::filesystem::path& ort_path,
    bool remove_source_onnx = true) {
    namespace fs = std::filesystem;

    std::error_code ec;
    if (!fs::exists(onnx_path, ec)) {
        throw std::runtime_error("Source ONNX text model does not exist");
    }

    const fs::path parent = ort_path.parent_path();
    if (!parent.empty()) {
        fs::create_directories(parent);
    }

    const std::wstring ort_name = ort_path.filename().wstring();
    const auto stamp = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const detail::ScopedTempDir tmp_dir{
        parent / usylibpp::strings::concat_strings(L".", ort_name, L".", usylibpp::strings::to_fixed_wstr(stamp))};
    fs::create_directories(tmp_dir.path);

    const fs::path tmp_ort = tmp_dir.path / ort_name;

    {
        Ort::SessionOptions so;
        so.SetIntraOpNumThreads(static_cast<int>(std::clamp(std::thread::hardware_concurrency(), 1u, 16u)));
        so.SetInterOpNumThreads(1);
        so.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        so.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
        so.DisableCpuMemArena();
        so.AddConfigEntry(kOrtSessionOptionsConfigSaveModelFormat, "ORT");
        so.AddConfigEntry(kOrtSessionOptionsGraphOptimizationsLoopLevel, "2");
        so.AddConfigEntry(kOrtSessionOptionsEnableParallelPrepack, "1");
        so.SetOptimizedModelFilePath(tmp_ort.c_str());

        // Creating the session runs all graph optimizations for this CPU and serializes tmp_ort.
        // Scoping ensures all file handles to onnx_path and tmp_ort are released before renaming/deleting.
        const Ort::Session session(env, onnx_path.c_str(), so);
    }

    if (!fs::exists(tmp_ort, ec)) {
        throw std::runtime_error("ONNX Runtime did not produce an optimized .ort model");
    }

    fs::rename(tmp_ort, ort_path);

    if (remove_source_onnx) {
        fs::remove(onnx_path, ec);
        const fs::path onnx_data = onnx_path.parent_path() /
                                   usylibpp::strings::concat_strings(onnx_path.filename().wstring(), L".data");
        if (fs::exists(onnx_data, ec)) {
            fs::remove(onnx_data, ec);
        }
    }
}

/// Convenience overload for short-lived processes (such as `usyseek-indexer`) that do not hold a long-lived `Ort::Env`.
inline void optimize_onnx_to_ort(
    const std::filesystem::path& onnx_path,
    const std::filesystem::path& ort_path,
    bool remove_source_onnx = true) {
    const Ort::Env env(ORT_LOGGING_LEVEL_ERROR, "usyseek-opt");
    optimize_onnx_to_ort(env, onnx_path, ort_path, remove_source_onnx);
}

} // namespace usyseek
