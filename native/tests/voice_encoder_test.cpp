#include "holos/ort_cpu.hpp"
#include "holos/speech.hpp"
#include "holos/voice_encoder.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <limits>
#include <numbers>
#include <string>
#include <vector>

namespace {
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void write_le(std::string& bytes, std::size_t start, unsigned n, unsigned width) {
    for (unsigned i=0; i<width; ++i)
        bytes[start+i]=static_cast<char>(n >> (i*8));
}

std::string wav(unsigned rate, unsigned frames) {
    std::string data(44+frames*2, '\0');
    data.replace(0,4,"RIFF");
    write_le(data,4,data.size()-8,4);
    data.replace(8,8,"WAVEfmt ");
    write_le(data,16,16,4);
    write_le(data,20,1,2);
    write_le(data,22,1,2);
    write_le(data,24,rate,4);
    write_le(data,28,rate*2,4);
    write_le(data,32,2,2);
    write_le(data,34,16,2);
    data.replace(36,4,"data");
    write_le(data,40,frames*2,4);
    for (unsigned i=0; i<frames; ++i) {
        const double t=static_cast<double>(i)/rate;
        const double envelope=std::pow(std::sin(4*std::numbers::pi*t),2);
        const double phase=2*std::numbers::pi*(140*t+0.8*std::sin(2.1*t));
        const auto sample=static_cast<std::int16_t>(8192*envelope*(std::sin(phase)+0.3*std::sin(3*phase)));
        write_le(data,44+i*2,static_cast<std::uint16_t>(sample),2);
    }
    return data;
}

void expect_wav_error(std::string_view bytes, std::string_view reason) {
    try {
        holos::decode_voice_reference(bytes);
    } catch (const holos::InvalidVoiceReference& error) {
        require(error.what()==reason,"incorrect WAV error");
        return;
    }
    throw std::runtime_error("invalid WAV accepted");
}

void run_contract() {
    auto data=wav(8'000,8'000);
    require(holos::decode_voice_reference(data).size()==24'000,"linear upsampling frame count");
    require(holos::decode_voice_reference(wav(48'000,48'001)).size()==24'000,"linear downsampling frame count");
    expect_wav_error(data.substr(0,43),"invalid_voice_wav");
    expect_wav_error(data.substr(0,data.size()-1),"invalid_voice_wav");
    auto broken=data;
    write_le(broken,40,16'002,4);
    expect_wav_error(broken,"invalid_voice_wav");
    broken=data;
    write_le(broken,28,8'000,4);
    expect_wav_error(broken,"invalid_voice_wav");
    broken=data;
    write_le(broken,22,2,2);
    expect_wav_error(broken,"unsupported_voice_wav");
    expect_wav_error(wav(8'000,7'999),"voice_clip_duration");
    expect_wav_error(wav(8'000,120'001),"voice_clip_duration");
    expect_wav_error(std::string(holos::voice_reference_max_bytes+1,'x'),"voice_clip_too_large");
    std::array<float, holos::voice_embedding_size> unit{};
    unit[0]=1;
    require(holos::SpeakerEmbedding(unit).values()[0]==1.f,"embedding storage parity");
    unit[1]=std::numeric_limits<float>::quiet_NaN();
    try {
        holos::SpeakerEmbedding invalid(unit);
    } catch (const holos::RuntimeError&) {
        return;
    }
    throw std::runtime_error("nonfinite embedding accepted");
}

void run_real(const char* encoder_assets, const char* speech_assets, const char* ort) {
    holos::VoiceEncoder encoder(encoder_assets,ort);
    auto voice=encoder.extract(wav(44'100,5*44'100));
    const auto repeat=encoder.extract(wav(44'100,5*44'100));
    require(std::equal(voice.values().begin(),voice.values().end(),repeat.values().begin()),"same WAV did not produce same vector");
    auto changed=encoder.extract(wav(24'000,3*24'000));
    require(!std::equal(voice.values().begin(),voice.values().end(),changed.values().begin()),"different WAV did not change vector");
    holos::SpeechModel speech(speech_assets,holos::open_ort_cpu(speech_assets,ort,2),false,false);
    constexpr std::string_view passage="Це перевірка українського озвучення.";
    const auto render=[&](const holos::SpeakerEmbedding* embedding) {
        std::vector<std::int16_t> output;
        speech.render(passage,1.f,[]{return false;},[&](auto pcm) {
            output.insert(output.end(),pcm.begin(),pcm.end());
            return true;
        },true,holos::HolosPreset::speaker84,embedding);
        require(output.size()>1024 && std::any_of(output.begin(),output.end(),[](auto sample){return sample>10 || sample<-10;}),"Holos did not produce non-silent PCM");
        return output;
    };
    require(render(&voice)!=render(nullptr),"custom embedding did not affect Holos output");
    std::cout<<"Pinned encoder and Holos generated non-silent 24 kHz PCM from synthetic mono WAV.\n";
}
}

int main(int argc,char** argv) {
    try {
        run_contract();
        if (argc==4) run_real(argv[1],argv[2],argv[3]);
        else if (argc!=1) return 2;
        return 0;
    } catch (const std::exception& error) {
        std::cerr<<error.what()<<'\n';
        return 1;
    }
}
