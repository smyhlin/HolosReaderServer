#include "opus_ogg.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>

int main() {
    constexpr int kRate = 24000;
    constexpr std::size_t kSamples = 24000; // 1.0s = 48,000 raw PCM16 bytes
    std::vector<std::int16_t> pcm(kSamples);
    for (std::size_t i = 0; i < kSamples; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(kRate);
        pcm[i] = static_cast<std::int16_t>(12000.0 * std::sin(2.0 * 3.141592653589793 * 440.0 * t));
    }

    // 1. Encode incrementally in 1200-sample chunks and verify RFC 7845 headers + bandwidth savings
    std::vector<std::uint8_t> ogg_bytes;
    int page_count = 0;
    holos::OggOpusStreamEncoder enc(kRate, [&](std::span<const std::uint8_t> page) {
        ++page_count;
        ogg_bytes.insert(ogg_bytes.end(), page.begin(), page.end());
        return true;
    });
    for (std::size_t off = 0; off < kSamples; off += 1200) {
        const std::size_t n = std::min<std::size_t>(1200, kSamples - off);
        if (!enc.push_pcm(std::span<const std::int16_t>(pcm.data() + off, n))) return 2;
    }
    if (!enc.finish()) return 3;
    if (page_count < 3) return 4;
    if (ogg_bytes.size() < 64 || std::memcmp(ogg_bytes.data(), "OggS", 4) != 0) return 5;
    const std::string raw_str(reinterpret_cast<const char*>(ogg_bytes.data()), ogg_bytes.size());
    if (raw_str.find("OpusHead") == std::string::npos || raw_str.find("OpusTags") == std::string::npos) return 6;
    const double ratio = static_cast<double>(kSamples * 2) / static_cast<double>(ogg_bytes.size());
    if (ratio < 8.0) {
        std::cerr << "Insufficient Opus compression ratio: " << ratio << "\n";
        return 7;
    }

    // 2. Demux Ogg pages and decode with libopus at 48 kHz, verifying presentation frame count
    ogg_sync_state oy{};
    ogg_sync_init(&oy);
    char* buf = ogg_sync_buffer(&oy, static_cast<long>(ogg_bytes.size()));
    std::memcpy(buf, ogg_bytes.data(), ogg_bytes.size());
    ogg_sync_wrote(&oy, static_cast<long>(ogg_bytes.size()));

    ogg_page og{};
    ogg_stream_state os{};
    bool os_init = false;
    int err = OPUS_OK;
    OpusDecoder* dec = opus_decoder_create(48000, 1, &err);
    if (!dec || err != OPUS_OK) return 8;

    std::uint16_t pre_skip = 0;
    std::int64_t final_granule = 0;
    std::vector<std::int16_t> decoded_all;
    std::vector<std::int16_t> frame(5760);
    int pkt_idx = 0;
    while (ogg_sync_pageout(&oy, &og) == 1) {
        if (!os_init) {
            ogg_stream_init(&os, ogg_page_serialno(&og));
            os_init = true;
        }
        ogg_stream_pagein(&os, &og);
        ogg_packet op{};
        while (ogg_stream_packetout(&os, &op) == 1) {
            if (pkt_idx == 0) {
                if (op.bytes < 19 || std::memcmp(op.packet, "OpusHead", 8) != 0) return 9;
                pre_skip = static_cast<std::uint16_t>(op.packet[10] | (op.packet[11] << 8));
            } else if (pkt_idx == 1) {
                if (op.bytes < 8 || std::memcmp(op.packet, "OpusTags", 8) != 0) return 10;
            } else {
                const int n = opus_decode(dec, op.packet, static_cast<opus_int32>(op.bytes), frame.data(), 5760, 0);
                if (n <= 0) return 11;
                decoded_all.insert(decoded_all.end(), frame.begin(), frame.begin() + n);
                if (op.e_o_s) final_granule = op.granulepos;
            }
            ++pkt_idx;
        }
    }
    opus_decoder_destroy(dec);
    if (os_init) ogg_stream_clear(&os);
    ogg_sync_clear(&oy);

    if (final_granule <= pre_skip) return 12;
    const std::size_t presentation_frames = static_cast<std::size_t>(final_granule - pre_skip);
    if (presentation_frames != 48000) {
        std::cerr << "Expected 48000 presentation frames, got " << presentation_frames << "\n";
        return 13;
    }
    bool nonzero = false;
    for (std::size_t i = pre_skip; i < std::min(decoded_all.size(), static_cast<std::size_t>(final_granule)); ++i) {
        if (std::abs(decoded_all[i]) > 100) { nonzero = true; break; }
    }
    if (!nonzero) return 14;

    // 3. Mid-stream cancellation must stop immediately
    int cancel_pages = 0;
    holos::OggOpusStreamEncoder cancel_enc(kRate, [&](std::span<const std::uint8_t>) {
        return ++cancel_pages < 2;
    });
    if (cancel_enc.push_pcm(pcm)) return 15;

    std::cout << "OPUS_OGG_OK bytes=" << ogg_bytes.size() << " raw=" << (kSamples * 2)
              << " ratio=" << ratio << "x presentation_frames_48k=" << presentation_frames << "\n";
    return 0;
}
