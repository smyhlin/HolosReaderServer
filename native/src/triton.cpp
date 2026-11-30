#include "holos/triton.hpp"
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <bit>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <type_traits>

namespace holos {
namespace {
using Json = nlohmann::json;
using Bytes = std::vector<std::uint8_t>;
constexpr std::size_t max_json = 64 * 1024;
constexpr std::size_t max_rpc_bytes = 8 * 1024 * 1024;
constexpr std::size_t max_metrics = 1024 * 1024;
constexpr std::string_view batched_decoder = "holos_decoder_batch";
constexpr std::string_view version = "1";

[[noreturn]] void fail(const char* code) { throw RuntimeError(code); }

const char* model(Stage stage) {
    switch (stage) {
    case Stage::encoder: return "holos_encoder";
    case Stage::prosody: return "holos_prosody";
    case Stage::source: return "holos_source";
    case Stage::decoder: return "holos_decoder_window";
    }
    fail("triton_invalid_stage");
}

std::string route(std::string_view worker, std::string_view op) {
    return std::string("/v2/models/") + std::string(worker) + "/versions/" + std::string(version) +
           "/" + std::string(op);
}

void init_curl() {
    static const CURLcode initialized = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (initialized != CURLE_OK) fail("triton_curl_initialization_failed");
}

using Url = std::unique_ptr<CURLU, decltype(&curl_url_cleanup)>;
using CurlString = std::unique_ptr<char, decltype(&curl_free)>;

CurlString url_part(CURLU* url, CURLUPart part) {
    char* raw = nullptr;
    if (curl_url_get(url, part, &raw, 0) != CURLUE_OK) raw = nullptr;
    return CurlString(raw, curl_free);
}

std::string base_url(std::string_view original) {
    init_curl();
    if (original.empty() || original.size() > 2048 ||
        original.find_first_of("\t\r\n") != std::string_view::npos ||
        original.find('\0') != std::string_view::npos) fail("triton_invalid_endpoint");
    Url url(curl_url(), curl_url_cleanup);
    const std::string value(original);
    if (!url || curl_url_set(url.get(), CURLUPART_URL, value.c_str(),
                             CURLU_DISALLOW_USER) != CURLUE_OK) fail("triton_invalid_endpoint");
    auto scheme = url_part(url.get(), CURLUPART_SCHEME);
    auto host = url_part(url.get(), CURLUPART_HOST);
    auto path = url_part(url.get(), CURLUPART_PATH);
    if (!scheme || std::string_view(scheme.get()) != "http" || !host || !path ||
        std::string_view(path.get()) != "/" || value.find_first_of("?#") != std::string::npos ||
        url_part(url.get(), CURLUPART_USER) || url_part(url.get(), CURLUPART_PASSWORD) ||
        url_part(url.get(), CURLUPART_OPTIONS)) fail("triton_invalid_endpoint");
    auto sanitized = url_part(url.get(), CURLUPART_URL);
    if (!sanitized) fail("triton_invalid_endpoint");
    std::string res(sanitized.get());
    if (!res.empty() && res.back() == '/') res.pop_back();
    return res;
}

struct Response {
    Bytes data;
    std::size_t limit;
    std::size_t json_length = 0;
    bool valid_header = false;
};

std::size_t read_body(char* stream, std::size_t size, std::size_t count, void* opaque) noexcept {
    auto& out = *static_cast<Response*>(opaque);
    if (size != 1 || count > out.limit - out.data.size()) return 0;
    try {
        const auto* first = reinterpret_cast<const std::uint8_t*>(stream);
        out.data.insert(out.data.end(), first, first + count);
    } catch (...) { return 0; }
    return count;
}


std::size_t read_header(char* stream, std::size_t size, std::size_t count, void* opaque) noexcept {
    if (size != 1) return 0;
    auto& out = *static_cast<Response*>(opaque);
    std::string_view line(stream, count);
    if (line.starts_with("HTTP/")) { // discard any informational header block
        out.valid_header = false;
        out.json_length = 0;
    }
    const auto colon = line.find(':');
    if (colon == std::string_view::npos) return count;
    auto name = line.substr(0, colon);
    constexpr std::string_view key = "inference-header-content-length";
    if (name.size() != key.size()) return count;
    for (std::size_t i = 0; i < key.size(); ++i) {
        const char c = name[i];
        if ((c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c) != key[i]) return count;
    }
    if (out.valid_header) return 0;
    auto v = line.substr(colon + 1);
    while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.remove_prefix(1);
    while (!v.empty() && (v.back() == '\r' || v.back() == '\n' || v.back() == ' ' || v.back() == '\t'))
        v.remove_suffix(1);
    auto [ptr, ec] = std::from_chars(v.data(), v.data() + v.size(), out.json_length);
    out.valid_header = ec == std::errc{} && ptr == v.data() + v.size() &&
        out.json_length > 0 && out.json_length <= max_json;
    if (!out.valid_header) return 0;
    return count;
}

using Curl = std::unique_ptr<CURL, decltype(&curl_easy_cleanup)>;
using Headers = std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)>;

void append(Headers& headers, const std::string& value) {
    auto* new_head = curl_slist_append(headers.get(), value.c_str());
    if (!new_head) fail("triton_unavailable");
    (void)headers.release();
    headers.reset(new_head);
}

Response rpc(const std::string& url, std::size_t cap, const Bytes* payload = nullptr,
             std::size_t header_length = 0, CURL* live_connection = nullptr) {
    // curl_easy_reset clears old body/header pointers while preserving the
    // connection pool. Only the serialized inference path supplies a handle.
    Curl owned(live_connection ? nullptr : curl_easy_init(), curl_easy_cleanup);
    auto* curl = live_connection ? live_connection : owned.get();
    if (!curl) fail("triton_unavailable");
    curl_easy_reset(curl);
    Headers headers(nullptr, curl_slist_free_all);
    Response response{{}, cap};
    auto set = [&](CURLoption option, auto arg) {
        if (curl_easy_setopt(curl, option, arg) != CURLE_OK) fail("triton_unavailable");
    };
    set(CURLOPT_URL, url.c_str());
    set(CURLOPT_NOSIGNAL, 1L);
    set(CURLOPT_PROTOCOLS_STR, "http");
    set(CURLOPT_FOLLOWLOCATION, 0L);
    set(CURLOPT_PROXY, "");
    set(CURLOPT_NOPROXY, "*");
    set(CURLOPT_CONNECTTIMEOUT_MS, 2000L);
    set(CURLOPT_TIMEOUT_MS, payload ? 20000L : 3000L);
    set(CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_1_1));
    set(CURLOPT_WRITEFUNCTION, read_body);
    set(CURLOPT_WRITEDATA, &response);
    set(CURLOPT_HEADERFUNCTION, read_header);
    set(CURLOPT_HEADERDATA, &response);
    if (payload) {
        append(headers, "Content-Type: application/octet-stream");
        append(headers, "Expect:");
        append(headers, "Inference-Header-Content-Length: " + std::to_string(header_length));
        set(CURLOPT_HTTPHEADER, headers.get());
        set(CURLOPT_POST, 1L);
        set(CURLOPT_POSTFIELDS, reinterpret_cast<const char*>(payload->data()));
        set(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(payload->size()));
    }
    if (curl_easy_perform(curl) != CURLE_OK) fail("triton_unavailable");
    long code = 0;
    if (curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code) != CURLE_OK ||
        code != 200) fail("triton_unavailable");
    if (payload) {
        char* content_type = nullptr;
        if (curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &content_type) != CURLE_OK ||
            !content_type || std::string_view(content_type).substr(0, std::string_view(content_type).find(';')) !=
                "application/octet-stream" || !response.valid_header) fail("triton_invalid_response");
    }
    return response;
}

bool safe_name(std::string_view s) {
    return !s.empty() && s.size() <= 64 && std::all_of(s.begin(), s.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    });
}

std::size_t elements(const std::vector<std::int64_t>& shape, const char* error) {
    if (shape.empty() || shape.size() > 3) fail(error);
    std::size_t result = 1;
    for (auto dim : shape) {
        if (dim <= 0 || static_cast<std::uint64_t>(dim) > max_rpc_bytes / result) fail(error);
        result *= static_cast<std::size_t>(dim);
    }
    return result;
}

template <typename T>
using Bits = std::conditional_t<std::is_same_v<T,float>, std::uint32_t, std::uint64_t>;

template <typename T>
void append_tensor(Bytes& bytes, const std::vector<T>& values) {
    if constexpr (std::endian::native == std::endian::little) {
        const auto offset = bytes.size();
        const auto size = values.size() * sizeof(T);
        bytes.resize(offset + size);
        std::memcpy(bytes.data() + offset, values.data(), size);
        return;
    }
    for (const auto value : values) {
        auto bits = std::bit_cast<Bits<T>>(value);
        for (std::size_t i = 0; i < sizeof(T); ++i) {
            bytes.push_back(static_cast<std::uint8_t>(bits & 0xff));
            bits >>= 8;
        }
    }
}

template <typename T>
std::vector<T> parse_tensor(std::span<const std::uint8_t> bytes) {
    if constexpr (std::endian::native == std::endian::little) {
        std::vector<T> out(bytes.size() / sizeof(T));
        std::memcpy(out.data(), bytes.data(), bytes.size());
        return out;
    }
    std::vector<T> out;
    out.reserve(bytes.size() / sizeof(T));
    while (!bytes.empty()) {
        Bits<T> bits = 0;
        for (std::size_t i = 0; i < sizeof(T); ++i)
            bits |= static_cast<Bits<T>>(bytes[i]) << (i * 8);
        out.push_back(std::bit_cast<T>(bits));
        bytes = bytes.subspan(sizeof(T));
    }
    return out;
}

std::pair<Bytes, std::size_t> encode(const Inputs& inputs, std::span<const std::string_view> outputs) {
    constexpr const char* err = "triton_invalid_tensor";
    if (inputs.empty() || inputs.size() > 6 || outputs.empty() || outputs.size() > 3) fail(err);
    Json in = Json::array();
    Json out = Json::array();
    std::vector<std::string_view> seen;
    std::size_t bytes_needed = 0;
    for (const auto& [name, tensor] : inputs) {
        if (!safe_name(name) || std::find(seen.begin(), seen.end(), name) != seen.end()) fail(err);
        seen.push_back(name);
        const auto count = elements(tensor.shape, err);
        std::visit([&](const auto& data) {
            using T = typename std::decay_t<decltype(data)>::value_type;
            if (data.size() != count || count > (max_rpc_bytes - bytes_needed) / sizeof(T)) fail(err);
            const auto bytes = count * sizeof(T);
            bytes_needed += bytes;
            in.push_back({{"name", name}, {"datatype", std::is_same_v<T,float> ? "FP32" : "INT64"},
                          {"shape", tensor.shape}, {"parameters", {{"binary_data_size", bytes}}}});
        }, tensor.values);
    }
    seen.clear();
    for (const auto name : outputs) {
        if (!safe_name(name) || std::find(seen.begin(), seen.end(), name) != seen.end()) fail(err);
        seen.push_back(name);
        out.push_back({{"name", name}, {"parameters", {{"binary_data", true}}}});
    }
    const auto json = Json{{"inputs", in}, {"outputs", out}}.dump();
    if (json.size() > max_json || json.size() + bytes_needed > max_rpc_bytes) fail(err);
    Bytes wire(json.begin(), json.end());
    wire.reserve(json.size() + bytes_needed);
    for (const auto& named : inputs)
        std::visit([&](const auto& data) { append_tensor(wire, data); }, named.second.values);
    return {std::move(wire), json.size()};
}

std::vector<Tensor> decode(const Response& response, std::string_view worker, std::span<const std::string_view> expected) {
    constexpr const char* err = "triton_invalid_response";
    if (response.json_length > response.data.size()) fail(err);
    try {
        const auto body = std::span(response.data);
        const auto head = body.first(response.json_length);
        auto remaining = body.subspan(response.json_length);
        const auto json = Json::parse(head.begin(), head.end());
        const auto& outs = json.at("outputs");
        if (json.at("model_name") != worker || json.at("model_version") != version ||
            !outs.is_array() || outs.size() != expected.size()) fail(err);
        std::vector<Tensor> decoded(expected.size());
        std::vector<bool> done(expected.size(), false);
        for (const auto& out : outs) {
            const auto name = out.at("name").get<std::string>();
            const auto i = std::find(expected.begin(), expected.end(), name);
            if (i == expected.end()) fail(err);
            const auto index = static_cast<std::size_t>(i - expected.begin());
            if (done[index]) fail(err);
            auto shape = out.at("shape").get<std::vector<std::int64_t>>();
            if (std::any_of(out.at("shape").begin(), out.at("shape").end(),
                            [](const auto& e) { return !e.is_number_integer(); })) fail(err);
            auto count = elements(shape, err);
            const auto& kind = out.at("datatype");
            const auto& raw_size = out.at("parameters").at("binary_data_size");
            if (!raw_size.is_number_unsigned()) fail(err);
            const auto size = raw_size.get<std::size_t>();
            if (size > remaining.size()) fail(err);
            auto bytes = remaining.first(size);
            if (kind == "FP32" && size == count * sizeof(float))
                decoded[index] = Tensor{std::move(shape), parse_tensor<float>(bytes)};
            else if (kind == "INT64" && size == count * sizeof(std::int64_t))
                decoded[index] = Tensor{std::move(shape), parse_tensor<std::int64_t>(bytes)};
            else fail(err);
            done[index] = true;
            remaining = remaining.subspan(size);
        }
        if (!remaining.empty()) fail(err);
        return decoded;
    } catch (const Json::exception&) {
        // Do not leak untrusted binary/JSON snippets from exception messages.
        fail(err);
    }
}
void require_gpu_config(std::string_view base, std::string_view worker, unsigned max_batch) {
    constexpr const char* err = "triton_incompatible_gpu_config";
    const auto response = rpc(std::string(base) + route(worker, "config"), max_json);
    try {
        const auto config = Json::parse(response.data.begin(), response.data.end());
        const auto& instances = config.at("instance_group");
        if (config.at("name") != worker || config.at("backend") != "onnxruntime" ||
            config.value("max_batch_size", 0U) != max_batch ||
            !instances.is_array() || instances.empty() ||
            std::any_of(instances.begin(), instances.end(), [](const auto& group) {
                return group.at("kind") != "KIND_GPU";
            }) || (max_batch && !config.at("dynamic_batching").is_object())) fail(err);
    } catch (const Json::exception&) {
        fail(err);
    }
}
} // namespace

struct TritonRuntime::Impl {
    Curl connection{curl_easy_init(), curl_easy_cleanup};
    std::mutex mutex;
};

TritonRuntime::TritonRuntime(std::string base, bool require_gpu, unsigned model_batch, unsigned window_batch)
    : base_(base_url(base)), require_gpu_(require_gpu), model_batch_(model_batch),
      window_batch_(window_batch), impl_(std::make_unique<Impl>()) {
    if (model_batch < 1 || model_batch > 8 || window_batch < 1 || window_batch > model_batch ||
        (!require_gpu && model_batch != 1)) fail("triton_invalid_batch_configuration");
    if (!impl_->connection) fail("triton_unavailable");
}
TritonRuntime::~TritonRuntime() = default;

void TritonRuntime::ready() const {
    (void)rpc(base_ + "/v2/health/ready", max_json);
    for (auto stage : {Stage::encoder, Stage::prosody, Stage::source, Stage::decoder}) {
        const bool batched = stage == Stage::decoder && model_batch_ > 1;
        const std::string_view worker = batched ? batched_decoder : model(stage);
        (void)rpc(base_ + route(worker, "ready"), max_json);
        if (require_gpu_) require_gpu_config(base_, worker, batched ? model_batch_ : 0);
    }
}

void TritonRuntime::live() const { (void)rpc(base_ + "/v2/health/live", max_json); }

std::string TritonRuntime::metrics(std::string_view base) const {
    auto response = rpc(base_url(base) + "/metrics", max_metrics);
    return {response.data.begin(), response.data.end()};
}

std::vector<Tensor> TritonRuntime::infer(Stage stage, const Inputs& inputs, std::span<const std::string_view> outputs) {
    return request(model(stage), inputs, outputs);
}

std::vector<Tensor> TritonRuntime::request(std::string_view worker, const Inputs& inputs,
                                           std::span<const std::string_view> outputs) {
    auto [body, header_length] = encode(inputs, outputs);
    std::lock_guard lock(impl_->mutex);
    auto response = rpc(base_ + route(worker, "infer"), max_rpc_bytes, &body, header_length,
                        impl_->connection.get());
    return decode(response, worker, outputs);
}
std::vector<Tensor> TritonRuntime::decode_windows(std::span<const DecoderWindow> windows) {
    if (model_batch_ == 1) return Runtime::decode_windows(windows);
    constexpr const char* err = "triton_invalid_tensor";
    constexpr std::int64_t channels = 512, samples_per_frame = 600, speaker_dim = 256;
    if (windows.empty() || windows.size() > window_batch_) fail(err);
    const auto width = static_cast<std::int64_t>(windows.front().frame_to_token.size());
    if (width < 1 || width > 80) fail(err);
    const auto batch = static_cast<std::int64_t>(windows.size());
    const auto samples = width * samples_per_frame;
    Inputs inputs{
        {"window_tokens", {{batch, channels, width}, F32{}}},
        {"f0", {{batch, 2*width}, F32{}}},
        {"energy", {{batch, 2*width}, F32{}}},
        {"source", {{batch, samples}, F32{}}},
        {"voice", {{batch, speaker_dim}, F32{}}},
    };
    for (auto& [name, tensor] : inputs) {
        const auto count = elements(tensor.shape, err);
        std::get<F32>(tensor.values).reserve(count);
    }
    auto& aligned = std::get<F32>(inputs[0].second.values);
    auto append = [&](std::size_t index, std::span<const float> values) {
        auto& data = std::get<F32>(inputs[index].second.values);
        data.insert(data.end(), values.begin(), values.end());
    };
    for (const auto& window : windows) {
        const auto& shape = window.acoustic_tokens.shape;
        const auto* tokens = std::get_if<F32>(&window.acoustic_tokens.values);
        const auto* voice = std::get_if<F32>(&window.voice.values);
        if (shape.size() != 3 || shape[0] != 1 || shape[1] != channels || shape[2] < 1 ||
            shape[2] > 512 || !tokens || tokens->size() != static_cast<std::size_t>(channels*shape[2]) ||
            window.frame_to_token.size() != static_cast<std::size_t>(width) ||
            window.f0.size() != static_cast<std::size_t>(2*width) || window.energy.size() != window.f0.size() ||
            window.source.size() != static_cast<std::size_t>(samples) ||
            window.voice.shape != I64{1, speaker_dim} || !voice || voice->size() != speaker_dim)
            fail(err);
        const auto length = shape[2];
        for (const auto index : window.frame_to_token)
            if (index < 0 || index >= length) fail(err);
        for (std::int64_t channel = 0; channel < channels; ++channel)
            for (const auto index : window.frame_to_token)
                aligned.push_back((*tokens)[channel*length + index]);
        append(1, window.f0);
        append(2, window.energy);
        append(3, window.source);
        append(4, *voice);
    }
    constexpr std::string_view names[]{"audio"};
    auto output = request(batched_decoder, inputs, names);
    const auto* audio = std::get_if<F32>(&output.front().values);
    if (!audio || output.front().shape != I64{batch, samples}) fail("triton_invalid_response");
    std::vector<Tensor> result;
    result.reserve(windows.size());
    for (std::int64_t row = 0; row < batch; ++row) {
        const auto begin = audio->begin() + row*samples;
        result.push_back({{1, samples}, F32(begin, begin + samples)});
    }
    return result;
}
} // namespace holos
