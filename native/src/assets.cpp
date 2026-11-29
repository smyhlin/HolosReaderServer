#include "holos/assets.hpp"
#include "holos/runtime.hpp"
#include <openssl/evp.h>
#include <array>
#include <fstream>
#include <memory>
#include <cstdint>
namespace holos {
namespace {
struct Spec { std::string_view name; std::uint64_t bytes; std::string_view sha256; };
constexpr Spec specs[] = {
    {"LICENSE", 15007, "0d944a9110fed9a9602d60e0423a272903e7bd21ab060490774efc77c2275e9f"},
    {"onnx/duration_predictor.onnx", 3700147, "c3eb91414d5ff8a7a239b7fe9e34e7e2bf8a8140d8375ffb14718b1c639325db"},
    {"onnx/text_encoder.onnx", 36416150, "c7befd5ea8c3119769e8a6c1486c4edc6a3bc8365c67621c881bbb774b9902ff"},
    {"onnx/tts.json", 8253, "42078d3aef1cd43ab43021f3c54f47d2d75ceb4e75f627f118890128b06a0d09"},
    {"onnx/unicode_indexer.json", 277676, "9bf7346e43883a81f8645c81224f786d43c5b57f3641f6e7671a7d6c493cb24f"},
    {"onnx/vector_estimator.onnx", 256534781, "883ac868ea0275ef0e991524dc64f16b3c0376efd7c320af6b53f5b780d7c61c"},
    {"onnx/vocoder.onnx", 101424195, "085de76dd8e8d5836d6ca66826601f615939218f90e519f70ee8a36ed2a4c4ba"},
    {"voice_styles/F1.json", 292046, "bbdec6ee00231c2c742ad05483df5334cab3b52fda3ba38e6a07059c4563dbc2"},
    {"voice_styles/F2.json", 292423, "7c722c6a72707b1a77f035d67f0d1351ba187738e06f7683e8c72b1df3477fc6"},
    {"voice_styles/F3.json", 290794, "12f6ef2573baa2defa1128069cb59f203e3ab67c92af77b42df8a0e3a2f7c6ab"},
    {"voice_styles/F4.json", 291808, "c2fa764c1225a76dfc3e2c73e8aa4f70d9ee48793860eb34c295fff01c2e032b"},
    {"voice_styles/F5.json", 291479, "45966e73316415626cf41a7d1c6f3b4c70dbc1ba2bee5c1978ef0ce33244fc8d"},
    {"voice_styles/M1.json", 291748, "e35604687f5d23694b8e91593a93eec0e4eca6c0b02bb8ed69139ab2ea6b0a5b"},
    {"voice_styles/M2.json", 292055, "b76cbf62bac707c710cf0ae5aba5e31eea1a6339a9734bfae33ab98499534a50"},
    {"voice_styles/M3.json", 290198, "ea1ac35ccb91b0d7ecad533a2fbd0eec10c91513d8951e3b25fbba99954e159b"},
    {"voice_styles/M4.json", 291522, "ca8eefad4fcd989c9379032ff3e50738adc547eeb5e221b82593a6d7b3bac303"},
    {"voice_styles/M5.json", 291469, "dd22b92740314321f8ae11c5e87f8dd60d060f15dd3a632b5adf77f471f77af2"},
    {"holos_onnx.json", 2566, "d83ca98a93515eef8bb85276bf5ae7710f07f6da39b87be3e6fedbfca4476919"},
    {"speaker-84.f32le", 1024, "25921e295aa9d6b11e4fe04280e9ca2527e964137feb15b0799ccf0822246be7"},
    {"speaker-43.f32le", 1024, "2bcc320b9268a02e991e765ab7d3d552384f6f6ce6894a64ba37a5293fc44a78"},
    {"encoder.onnx", 266448569, "948e4ebcc0fac1c8a31f5804d65459275a841cffff78e75d11b4fb14ae183060"},
    {"prosody.onnx", 68411510, "ac5ca06e46b4e4c44670ecb94744e4f5d4214931bfb070b1c63e9f50dbe5e901"},
    {"source.onnx", 2467810, "ced5242be197382289663f8a0b2760c92593b7c8a4dfedb976e43b0420aeac6b"},
    {"decoder_window.onnx", 209942803, "d75b9820a694a8bd6468aa6925817603f0853e2f906afd34cb3723772f65ee64"},
    {"flashsr.onnx", 498624, "e255c76b227f16f7f392cc43677c38bd2c5aa129f042a2ba3eb03fb29e470c7a"},
    {"stress.native.tsv", 0, "576a94a599f826b022d45c257e6e43ca779dbe1655e25f2c9709d85f5228010d"},
};
const Spec& lookup(std::string_view name) {
    for (const auto& spec : specs) if (spec.name == name) return spec;
    throw RuntimeError("model_asset_unknown");
}
void read_verified(const std::filesystem::path& directory, const Spec& spec,
                   std::vector<unsigned char>* data) {
    auto file = std::ifstream(directory / spec.name,std::ios::binary);
    if (!file) throw RuntimeError("model_asset_unreadable");
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> md(EVP_MD_CTX_new(),EVP_MD_CTX_free);
    if (!md || EVP_DigestInit_ex(md.get(), EVP_sha256(), nullptr) != 1)
        throw RuntimeError("hash_initialization_failed");
    std::array<unsigned char, 64*1024> bytes{};
    const auto limit = spec.bytes ? spec.bytes : 96*1024*1024;
    std::uint64_t seen=0;
    while (file) {
        file.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
        const auto n = static_cast<std::size_t>(file.gcount());
        seen += n;
        if (seen > limit || EVP_DigestUpdate(md.get(), bytes.data(), n)!=1)
            throw RuntimeError("model_asset_verification_failed");
        if (data) data->insert(data->end(), bytes.begin(), bytes.begin()+n);
    }
    if (!file.eof() || (spec.bytes && seen != spec.bytes))
        throw RuntimeError("model_asset_verification_failed");
    unsigned size=0;
    std::array<unsigned char,EVP_MAX_MD_SIZE> digest{};
    if (EVP_DigestFinal_ex(md.get(),digest.data(),&size)!=1 || size!=32)
        throw RuntimeError("model_asset_verification_failed");
    constexpr std::string_view hex="0123456789abcdef";
    for (unsigned i=0;i<size;++i)
        if (spec.sha256[2*i]!=hex[digest[i]>>4] || spec.sha256[2*i+1]!=hex[digest[i]&15])
            throw RuntimeError("model_asset_checksum_failed");
}
}
void verify_asset(const std::filesystem::path& dir, std::string_view name) {
    read_verified(dir,lookup(name),nullptr);
}
std::vector<unsigned char> checked_asset(const std::filesystem::path& dir, std::string_view name) {
    const auto& spec=lookup(name);
    if (spec.bytes>1024*1024 || !spec.bytes) throw RuntimeError("model_asset_too_large");
    std::vector<unsigned char> data;
    data.reserve(spec.bytes);
    read_verified(dir,spec,&data);
    return data;
}
}
