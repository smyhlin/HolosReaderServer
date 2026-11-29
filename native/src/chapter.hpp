#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <stdexcept>
#include <string>

namespace holos {

// The caller owns a new, private directory for this generation. Only a
// completed generation may be served. Dropping the caller's directory also
// disposes of an interrupted render.
class ChapterWriter {
    std::filesystem::path dir_;
    std::ofstream wav_, index_;
    uint32_t bytes_ = 0, start_ = 0, blocks_ = 0;
    int previous_ = -1;
    unsigned rate_;
    bool open_ = false, published_ = false;
    static constexpr uint32_t byte_limit = 256u * 1024 * 1024;
    void word(uint32_t value, unsigned width) {
        for (unsigned i = 0; i < width; ++i) wav_.put(static_cast<char>(value >> (8 * i)));
    }
public:
    explicit ChapterWriter(const std::filesystem::path& dir, unsigned rate=24000) : dir_(dir), rate_(rate) {
        if (rate!=24000 && rate!=44100 && rate!=48000) throw std::runtime_error("invalid_rate");
        if (!std::filesystem::create_directory(dir)) throw std::runtime_error("generation_exists");
        std::filesystem::permissions(dir, std::filesystem::perms::owner_all);
        wav_.exceptions(std::ios::badbit | std::ios::failbit);
        index_.exceptions(std::ios::badbit | std::ios::failbit);
        wav_.open(dir / "chapter.wav.part", std::ios::binary);
        index_.open(dir / "chapter.wav.idx.part", std::ios::binary);
        wav_.write("RIFF", 4); word(0, 4); wav_.write("WAVEfmt ", 8);
        word(16, 4); word(1, 2); word(1, 2); word(rate_, 4);
        word(rate_*2, 4); word(2, 2); word(16, 2); wav_.write("data", 4); word(0, 4);
    }
    void begin(int id) {
        if (published_ || open_ || id <= previous_) throw std::runtime_error("invalid_block");
        previous_ = id;
        start_ = bytes_ / 2;
        open_ = true;
    }
    void append(std::span<const int16_t> samples) {
        if (!open_ || samples.size() > (byte_limit - bytes_) / 2)
            throw std::runtime_error("chapter_limit");
        for (auto sample : samples) word(static_cast<uint16_t>(sample), 2);
        bytes_ += static_cast<uint32_t>(samples.size_bytes());
    }
    void finish_block(unsigned pause_ms=260) {
        auto speech = bytes_ / 2 - start_;
        if (!open_ || !speech) throw std::runtime_error("empty_block");
        index_ << previous_ << '\t' << start_ << '\t' << speech << '\n';
        static constexpr std::array<int16_t, 48000*260/1000> pause{};
        append(std::span(pause).first(rate_*pause_ms/1000));
        ++blocks_;
        open_ = false;
    }
    void publish() {
        if (open_ || !blocks_ || published_) throw std::runtime_error("incomplete_chapter");
        wav_.seekp(4); word(bytes_ + 36, 4);
        wav_.seekp(40); word(bytes_, 4);
        wav_.close(); index_.close();
        std::ofstream ready;
        ready.exceptions(std::ios::badbit | std::ios::failbit);
        ready.open(dir_ / "chapter.wav.ready.part", std::ios::binary);
        ready << "version=2\nsampleRate=" << rate_ << "\ndataBytes=" << bytes_ << "\nblockCount=" << blocks_ << '\n';
        ready.close();
        for (auto name : {"chapter.wav", "chapter.wav.idx", "chapter.wav.ready"})
            std::filesystem::rename(dir_ / (std::string(name) + ".part"), dir_ / name);
        published_ = true;
    }
};
}
