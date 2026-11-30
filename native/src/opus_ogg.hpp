#pragma once
#ifdef HOLOS_OGG_OPUS

#include <ogg/ogg.h>
#include <opus/opus.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace holos {

// Incremental RFC 7845 Ogg Opus encoder for 24 kHz / 48 kHz mono PCM16 live streams (#18).
// Presentation timeline: frame 0 begins after OpusHead pre-skip; final granulepos excludes end padding.
class OggOpusStreamEncoder {
public:
    using EmitFn = std::function<bool(std::span<const std::uint8_t>)>;

    static constexpr int kBitrateBps = 32000;
    static constexpr int kFrameDurationMs = 20;

    OggOpusStreamEncoder(int input_rate, EmitFn emit, std::uint32_t serial = 0x484F4C53u)
        : input_rate_(input_rate),
          frame_samples_(input_rate / (1000 / kFrameDurationMs)),
          granule_scale_(48000 / input_rate),
          emit_(std::move(emit)) {
        if (input_rate_ != 24000 && input_rate_ != 48000) {
            throw std::invalid_argument("unsupported_opus_input_rate");
        }
        int err = OPUS_OK;
        enc_ = opus_encoder_create(input_rate_, 1, OPUS_APPLICATION_VOIP, &err);
        if (!enc_ || err != OPUS_OK) throw std::runtime_error("opus_encoder_create_failed");
        opus_encoder_ctl(enc_, OPUS_SET_BITRATE(kBitrateBps));
        opus_encoder_ctl(enc_, OPUS_SET_VBR(1));
        opus_encoder_ctl(enc_, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
        opus_int32 lookahead = 0;
        opus_encoder_ctl(enc_, OPUS_GET_LOOKAHEAD(&lookahead));
        pre_skip_48k_ = static_cast<std::uint16_t>(lookahead * granule_scale_);
        if (ogg_stream_init(&os_, static_cast<int>(serial)) != 0) {
            opus_encoder_destroy(enc_);
            enc_ = nullptr;
            throw std::runtime_error("ogg_stream_init_failed");
        }
        stream_init_ = true;
        pending_.reserve(static_cast<std::size_t>(frame_samples_) * 2);
    }

    ~OggOpusStreamEncoder() {
        if (stream_init_) ogg_stream_clear(&os_);
        if (enc_) opus_encoder_destroy(enc_);
    }

    OggOpusStreamEncoder(const OggOpusStreamEncoder&) = delete;
    OggOpusStreamEncoder& operator=(const OggOpusStreamEncoder&) = delete;

    std::uint16_t pre_skip_48k() const noexcept { return pre_skip_48k_; }
    std::uint64_t total_input_samples() const noexcept { return total_input_samples_; }

    bool write_headers() {
        if (headers_written_) return true;
        headers_written_ = true;
        // RFC 7845 Section 5.1 OpusHead (19 bytes)
        std::array<unsigned char, 19> head{};
        std::memcpy(head.data(), "OpusHead", 8);
        head[8] = 1; // version
        head[9] = 1; // channels
        head[10] = static_cast<unsigned char>(pre_skip_48k_ & 0xFFu);
        head[11] = static_cast<unsigned char>((pre_skip_48k_ >> 8) & 0xFFu);
        head[12] = static_cast<unsigned char>(input_rate_ & 0xFF);
        head[13] = static_cast<unsigned char>((input_rate_ >> 8) & 0xFF);
        head[14] = static_cast<unsigned char>((input_rate_ >> 16) & 0xFF);
        head[15] = static_cast<unsigned char>((input_rate_ >> 24) & 0xFF);
        head[16] = 0; head[17] = 0; // output gain 0 dB
        head[18] = 0; // channel mapping family 0

        ogg_packet p0{};
        p0.packet = head.data();
        p0.bytes = static_cast<long>(head.size());
        p0.b_o_s = 1;
        p0.e_o_s = 0;
        p0.granulepos = 0;
        p0.packetno = packetno_++;
        ogg_stream_packetin(&os_, &p0);
        if (!flush_pages()) return false;

        // RFC 7845 Section 5.2 OpusTags
        const char vendor[] = "HolosReaderServer";
        const std::uint32_t vlen = static_cast<std::uint32_t>(sizeof(vendor) - 1);
        std::vector<unsigned char> tags(8 + 4 + vlen + 4, 0);
        std::memcpy(tags.data(), "OpusTags", 8);
        tags[8] = static_cast<unsigned char>(vlen & 0xFFu);
        tags[9] = static_cast<unsigned char>((vlen >> 8) & 0xFFu);
        tags[10] = static_cast<unsigned char>((vlen >> 16) & 0xFFu);
        tags[11] = static_cast<unsigned char>((vlen >> 24) & 0xFFu);
        std::memcpy(tags.data() + 12, vendor, vlen);

        ogg_packet p1{};
        p1.packet = tags.data();
        p1.bytes = static_cast<long>(tags.size());
        p1.b_o_s = 0;
        p1.e_o_s = 0;
        p1.granulepos = 0;
        p1.packetno = packetno_++;
        ogg_stream_packetin(&os_, &p1);
        return flush_pages();
    }

    bool push_pcm(std::span<const std::int16_t> pcm) {
        if (finished_) return false;
        if (!headers_written_ && !write_headers()) return false;
        total_input_samples_ += pcm.size();
        pending_.insert(pending_.end(), pcm.begin(), pcm.end());
        std::size_t consumed = 0;
        int batch = 0;
        while (pending_.size() - consumed >= static_cast<std::size_t>(frame_samples_)) {
            if (!encode_frame(pending_.data() + consumed, false)) return false;
            consumed += static_cast<std::size_t>(frame_samples_);
            if (++batch >= 5) {
                if (!flush_pages()) return false;
                batch = 0;
            }
        }
        if (consumed > 0) pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(consumed));
        return flush_pages();
    }

    bool finish() {
        if (finished_) return true;
        finished_ = true;
        if (!headers_written_ && !write_headers()) return false;
        const std::uint64_t frame_48k =
            static_cast<std::uint64_t>(frame_samples_) * static_cast<std::uint64_t>(granule_scale_);
        const std::uint64_t target_end_48k =
            static_cast<std::uint64_t>(pre_skip_48k_) +
            total_input_samples_ * static_cast<std::uint64_t>(granule_scale_);

        std::vector<std::int16_t> tail(static_cast<std::size_t>(frame_samples_), 0);
        if (!pending_.empty()) {
            std::memcpy(tail.data(), pending_.data(), pending_.size() * sizeof(std::int16_t));
            pending_.clear();
            const bool is_final = (encoded_samples_48k_ + frame_48k) >= target_end_48k;
            if (!encode_frame(tail.data(), is_final)) return false;
            if (is_final) return flush_pages();
            std::fill(tail.begin(), tail.end(), 0);
        }
        // Flush zero-padded lookahead frames until decoded capacity >= pre_skip + input duration.
        while (true) {
            const bool is_final = (encoded_samples_48k_ + frame_48k) >= target_end_48k;
            if (!encode_frame(tail.data(), is_final)) return false;
            if (is_final) break;
        }
        return flush_pages();
    }

private:
    bool encode_frame(const std::int16_t* pcm, bool eos) {
        std::array<unsigned char, 4000> out{};
        const opus_int32 nbytes = opus_encode(enc_, pcm, frame_samples_, out.data(), static_cast<opus_int32>(out.size()));
        if (nbytes < 0) return false;
        encoded_samples_48k_ += static_cast<std::uint64_t>(frame_samples_) * static_cast<std::uint64_t>(granule_scale_);
        const std::uint64_t target_end_48k =
            static_cast<std::uint64_t>(pre_skip_48k_) + total_input_samples_ * static_cast<std::uint64_t>(granule_scale_);
        const std::uint64_t gpos = eos ? target_end_48k : encoded_samples_48k_;
        ogg_packet pkt{};
        pkt.packet = out.data();
        pkt.bytes = nbytes;
        pkt.b_o_s = 0;
        pkt.e_o_s = eos ? 1 : 0;
        pkt.granulepos = static_cast<ogg_int64_t>(gpos);
        pkt.packetno = packetno_++;
        ogg_stream_packetin(&os_, &pkt);
        return true;
    }

    bool flush_pages() {
        ogg_page og{};
        while (ogg_stream_flush(&os_, &og) != 0) {
            std::vector<std::uint8_t> page;
            page.reserve(static_cast<std::size_t>(og.header_len + og.body_len));
            page.insert(page.end(), og.header, og.header + og.header_len);
            page.insert(page.end(), og.body, og.body + og.body_len);
            if (!emit_(page)) return false;
        }
        return true;
    }

    int input_rate_ = 24000;
    int frame_samples_ = 480;
    int granule_scale_ = 2;
    std::uint16_t pre_skip_48k_ = 0;
    EmitFn emit_;
    OpusEncoder* enc_ = nullptr;
    ogg_stream_state os_{};
    bool stream_init_ = false;
    bool headers_written_ = false;
    bool finished_ = false;
    ogg_int64_t packetno_ = 0;
    std::uint64_t total_input_samples_ = 0;
    std::uint64_t encoded_samples_48k_ = 0;
    std::vector<std::int16_t> pending_;
};

} // namespace holos
#endif
