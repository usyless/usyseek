#include "check.hpp"

#include <usyseek/ort_optimize.hpp>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;

namespace {

struct TempDir {
    fs::path path;
    explicit TempDir(const char* tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("usyseek_" + std::string{tag} + "_" + std::to_string(stamp));
        fs::create_directories(path);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    TempDir(TempDir&&) = delete;
    TempDir& operator=(TempDir&&) = delete;
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

// Minimal protobuf wire encoder for a tiny valid ONNX ModelProto (MatMul with a [32, 16] float32 weight).
void pb_varint(std::string& out, uint64_t v) {
    while (v >= 0x80u) {
        out.push_back(static_cast<char>((v & 0x7Fu) | 0x80u));
        v >>= 7u;
    }
    out.push_back(static_cast<char>(v));
}

void pb_tag(std::string& out, uint32_t field, uint32_t wire) {
    pb_varint(out, (static_cast<uint64_t>(field) << 3u) | wire);
}

void pb_int64(std::string& out, uint32_t field, int64_t v) {
    pb_tag(out, field, 0);
    pb_varint(out, static_cast<uint64_t>(v));
}

void pb_bytes(std::string& out, uint32_t field, std::string_view data) {
    pb_tag(out, field, 2);
    pb_varint(out, data.size());
    out.append(data.data(), data.size());
}

std::string make_value_info(std::string_view name, int64_t d0, int64_t d1) {
    std::string shape;
    for (const int64_t d : {d0, d1}) {
        std::string dim;
        pb_int64(dim, 1, d); // TensorShapeProto.Dimension.dim_value
        pb_bytes(shape, 1, dim);
    }
    std::string tensor_type;
    pb_int64(tensor_type, 1, 1); // FLOAT
    pb_bytes(tensor_type, 2, shape);

    std::string type_proto;
    pb_bytes(type_proto, 1, tensor_type);

    std::string vi;
    pb_bytes(vi, 1, name);
    pb_bytes(vi, 2, type_proto);
    return vi;
}

std::string build_matmul_onnx(const std::vector<float>& w, int64_t k, int64_t n) {
    // NodeProto: MatMul(X, W) -> Y
    std::string node;
    pb_bytes(node, 1, "X");
    pb_bytes(node, 1, "W");
    pb_bytes(node, 2, "Y");
    pb_bytes(node, 4, "MatMul");

    // TensorProto: W [k, n] float32 (raw_data = 2048 bytes > 1024 min externalizer size)
    std::string init;
    pb_int64(init, 1, k);
    pb_int64(init, 1, n);
    pb_int64(init, 2, 1); // FLOAT
    pb_bytes(init, 8, "W");
    std::string raw(w.size() * sizeof(float), '\0');
    std::memcpy(raw.data(), w.data(), raw.size());
    pb_bytes(init, 9, raw);

    // GraphProto
    std::string graph;
    pb_bytes(graph, 1, node);
    pb_bytes(graph, 2, "tiny_matmul");
    pb_bytes(graph, 5, init);
    pb_bytes(graph, 11, make_value_info("X", 1, k));
    pb_bytes(graph, 12, make_value_info("Y", 1, n));

    // OperatorSetIdProto (domain="", version=18)
    std::string opset;
    pb_bytes(opset, 1, "");
    pb_int64(opset, 2, 18);

    // ModelProto
    std::string model;
    pb_int64(model, 1, 8); // ir_version = 8
    pb_bytes(model, 7, graph);
    pb_bytes(model, 8, opset);
    return model;
}

void optimizes_and_runs_ort_model() {
    constexpr int64_t K = 32;
    constexpr int64_t N = 16;
    std::vector<float> weights(static_cast<size_t>(K * N));
    for (int64_t r = 0; r < K; ++r) {
        for (int64_t c = 0; c < N; ++c) {
            weights[static_cast<size_t>(r * N + c)] = static_cast<float>((r + 1) * (c + 1)) * 0.01f;
        }
    }

    const TempDir dir("ort_opt");
    const fs::path onnx_path = dir.path / "demo-text.onnx";
    const fs::path ort_path = dir.path / "demo-text.ort";

    const std::string onnx_bytes = build_matmul_onnx(weights, K, N);
    {
        std::ofstream f(onnx_path, std::ios::binary);
        f.write(onnx_bytes.data(), static_cast<std::streamsize>(onnx_bytes.size()));
    }
    CHECK(fs::exists(onnx_path));

    Ort::Env env(ORT_LOGGING_LEVEL_ERROR, "ort-optimize-test");
    usyseek::optimize_onnx_to_ort(env, onnx_path, ort_path, true);

    CHECK(fs::exists(ort_path));
    CHECK(!fs::exists(onnx_path));

    // Load the optimized .ort model using the production session options and verify output.
    const Ort::SessionOptions so = usyseek::make_text_session_options();
    Ort::Session sess(env, ort_path.c_str(), so);
    CHECK(sess.GetInputCount() == 1);
    CHECK(sess.GetOutputCount() == 1);

    std::vector<float> input(static_cast<size_t>(K), 1.0f);
    const std::array<int64_t, 2> in_shape{1, K};
    const auto mem_info = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    Ort::Value in_tensor = Ort::Value::CreateTensor<float>(mem_info, input.data(), input.size(), in_shape.data(), in_shape.size());

    const char* in_names[] = {"X"};
    const char* out_names[] = {"Y"};
    auto outputs = sess.Run(Ort::RunOptions{nullptr}, in_names, &in_tensor, 1, out_names, 1);
    CHECK(outputs.size() == 1);
    const float* out_data = outputs[0].GetTensorData<float>();
    for (int64_t c = 0; c < N; ++c) {
        float expected = 0.0f;
        for (int64_t r = 0; r < K; ++r) {
            expected += input[static_cast<size_t>(r)] * weights[static_cast<size_t>(r * N + c)];
        }
        CHECK(std::fabs(out_data[c] - expected) < 1e-4f);
    }
}

} // namespace

int main() {
    try {
        optimizes_and_runs_ort_model();
    } catch (const std::exception& e) {
        (void)std::fprintf(stderr, "ort_optimize_test: %s\n", e.what());
        return 1;
    } catch (...) {
        (void)std::fputs("ort_optimize_test: unexpected exception\n", stderr);
        return 1;
    }
    return usyseek::test::failures != 0;
}
