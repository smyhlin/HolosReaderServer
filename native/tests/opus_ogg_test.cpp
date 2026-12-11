#include "opus_ogg.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>

namespace {

int verify_roundtrip(int rate, std::size_t input_samples, std::size_t expected_48k_frames, double min_ratio) {
    std::vector<std::int16_t> pcm(input_samples);
    for (std::size_t i = 0; i < input_samples; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(rate);
        pcm[i] = static_cast<std::int16_t>(12000.0 * std::sin(2.0 * 3.141592653589793 * 440.0 * t));
    }

    std::vector<std::uint8_t> ogg_bytes;
    int page_count = 0;
    holos::OggOpusStreamEncoder enc(rate, [&](std::span<const std::uint8_t> page) {
        ++page_count;
        ogg_bytes.insert(ogg_bytes.end(), page.begin(), page.end());
        return true;
    });
    for (std::size_t off = 0; off < input_samples; off += 317) {
        const std::size_t n = std::min<std::size_t>(317, input_samples - off);
        if (!enc.push_pcm(std::span<const std::int16_t>(pcm.data() + off, n))) return 10;
    }
    if (!enc.finish()) return 11;
    if (page_count < 3) return 12;
    if (ogg_bytes.size() < 64 || std::memcmp(ogg_bytes.data(), "OggS", 4) != 0) return 13;

    const double ratio = static_cast<double>(input_samples * 2) / static_cast<double>(ogg_bytes.size());
    if (min_ratio > 0.0 && ratio < min_ratio) {
        std::cerr << "Low ratio " << ratio << " for rate=" << rate << " samples=" << input_samples << "\n";
        return 14;
    }

    // Demux Ogg & decode every packet at 48 kHz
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
    if (!dec || err != OPUS_OK) return 15;

    std::uint16_t pre_skip = 0;
    std::int64_t final_granule = -1;
    bool saw_eos = false;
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
                if (op.bytes < 19 || std::memcmp(op.packet, "OpusHead", 8) != 0) return 16;
                pre_skip = static_cast<std::uint16_t>(op.packet[10] | (op.packet[11] << 8));
            } else if (pkt_idx == 1) {
                if (op.bytes < 8 || std::memcmp(op.packet, "OpusTags", 8) != 0) return 17;
            } else {
                const int n = opus_decode(dec, op.packet, static_cast<opus_int32>(op.bytes), frame.data(), 5760, 0);
                if (n <= 0) return 18;
                decoded_all.insert(decoded_all.end(), frame.begin(), frame.begin() + n);
                if (op.e_o_s) {
                    saw_eos = true;
                    final_granule = op.granulepos;
                }
            }
            ++pkt_idx;
        }
    }
    opus_decoder_destroy(dec);
    if (os_init) ogg_stream_clear(&os);
    ogg_sync_clear(&oy);

    if (!saw_eos || final_granule < static_cast<std::int64_t>(pre_skip)) return 19;
    // CRITICAL: actual decoded sample capacity MUST be >= final_granule (no tail truncation!)
    if (decoded_all.size() < static_cast<std::size_t>(final_granule)) {
        std::cerr << "TAIL TRUNCATION rate=" << rate << " in=" << input_samples
                  << " decoded=" << decoded_all.size() << " < final_granule=" << final_granule << "\n";
        return 20;
    }
    const std::size_t presented = static_cast<std::size_t>(final_granule) - pre_skip;
    if (presented != expected_48k_frames) {
        std::cerr << "WRONG PRESENTED COUNT rate=" << rate << " in=" << input_samples
                  << " got=" << presented << " expected=" << expected_48k_frames << "\n";
        return 21;
    }
    bool nonzero = false;
    for (std::size_t i = pre_skip; i < static_cast<std::size_t>(final_granule); ++i) {
        if (std::abs(decoded_all[i]) > 100) { nonzero = true; break; }
    }
    if (expected_48k_frames > 0 && !nonzero) return 22;
    return 0;
}

} // namespace

int main() {
    struct Case { int rate; std::size_t samples; std::size_t expected_48k; double min_ratio; };
    const Case cases[] = {
        {24000, 479, 958, 0.0},
        {24000, 1439, 2878, 0.0},
        {48000, 959, 959, 0.0},
        {48000, 2879, 2879, 0.0},
        {24000, 480, 960, 0.0},
        {24000, 24000, 48000, 8.0},
        {48000, 48000, 48000, 12.0},
    };
    for (const auto& c : cases) {
        const int rc = verify_roundtrip(c.rate, c.samples, c.expected_48k, c.min_ratio);
        if (rc != 0) return rc;
    }

    // Cancellation during audio pages (after OpusHead + OpusTags headers have already been emitted)
    std::vector<std::int16_t> long_pcm(24000, 1000);
    int audio_pages = 0;
    int total_pages = 0;
    holos::OggOpusStreamEncoder cancel_enc(24000, [&](std::span<const std::uint8_t>) {
        ++total_pages;
        if (total_pages > 2) ++audio_pages;
        return audio_pages < 2; // allow 2 headers + 1 audio page, cancel on 2nd audio page
    });
    if (cancel_enc.push_pcm(long_pcm)) return 30;
    if (audio_pages != 2) return 31;

    std::cout << "OPUS_OGG_ALL_CASES_OK count=7 audio_cancel_ok=1\n";
    return 0;
}
