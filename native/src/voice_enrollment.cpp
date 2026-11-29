#include "holos/voice_enrollment.hpp"

#include <nlohmann/json.hpp>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <map>
#include <mutex>

namespace holos {
namespace {

using Json = nlohmann::json;
constexpr auto encoder = "31c2cd3a8b9d7849b7fd9c485f28b469148a71db4ee01362d93e720f5a881fc1";
constexpr std::string_view owner = "deployment-owner-v1";
constexpr std::size_t max_voices = 8;

struct File {
    explicit File(int fd) : fd(fd) {
        if (fd < 0) throw RuntimeError("voice_storage_unavailable");
    }
    ~File() { ::close(fd); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    const int fd;
};

std::string hex(std::span<const unsigned char> bytes) {
    constexpr std::string_view digits = "0123456789abcdef";
    std::string result;
    for (auto byte : bytes) {
        result += digits[byte >> 4];
        result += digits[byte & 15];
    }
    return result;
}

bool is_hex(std::string_view key, std::size_t bytes) {
    return key.size() == bytes*2 && key.find_first_not_of("0123456789abcdef") == key.npos;
}

std::string new_id() {
    std::array<unsigned char,16> bytes;
    if (RAND_bytes(bytes.data(), bytes.size()) != 1) throw RuntimeError("voice_id_generation_failed");
    return "holos-private-" + hex(bytes);
}

bool valid_id(std::string_view id) {
    return id.starts_with("holos-private-") && is_hex(id.substr(14),16);
}

struct Record {
    std::string fingerprint;
    PrivateVoice voice;
};

std::string voice_recipe(const SpeakerEmbedding& speaker) {
    std::string bytes = std::string("holos-private-voice-v1\n") + encoder + '\n';
    for (float value : speaker.values()) {
        const auto bits = std::bit_cast<std::uint32_t>(value);
        for (unsigned shift=0; shift<32; shift+=8) bytes.push_back(static_cast<char>(bits >> shift));
    }
    std::array<unsigned char,32> digest;
    SHA256(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size(), digest.data());
    return "holos-custom-" + hex(digest);
}

void check_private_file(int fd, bool directory) {
    struct stat stat{};
    if (::fstat(fd,&stat) != 0 || stat.st_uid != ::geteuid() || (stat.st_mode & 0077) ||
        (directory ? !S_ISDIR(stat.st_mode) : !S_ISREG(stat.st_mode)))
        throw RuntimeError("voice_storage_requires_private_permissions");
}

Record read_record(int directory, const std::string& name) {
    File file(::openat(directory, name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    check_private_file(file.fd,false);
    std::array<char,8192> bytes;
    std::size_t used=0;
    while (used < bytes.size()) {
        const ssize_t n=::read(file.fd,bytes.data()+used,bytes.size()-used);
        if (n<0 && errno==EINTR) continue;
        if (n<0) throw RuntimeError("voice_storage_read_failed");
        if (!n) break;
        used+=static_cast<std::size_t>(n);
    }
    if (used==bytes.size()) throw RuntimeError("invalid_voice_storage_record");
    auto json=Json::parse(bytes.data(),bytes.data()+used);
    if (json.at("version")!=1 || json.at("owner")!=owner || json.at("encoder")!=encoder)
        throw RuntimeError("unsupported_voice_storage_record");
    Record result{json.at("fingerprint").get<std::string>(),{json.at("id").get<std::string>(),{}, {}}};
    if (!is_hex(result.fingerprint,32) || !valid_id(result.voice.id))
        throw RuntimeError("invalid_voice_storage_record");
    if (const auto& vector=json.at("vector"); !vector.is_null()) {
        result.voice.speaker=std::make_shared<SpeakerEmbedding>(vector.get<F32>());
        result.voice.recipe=voice_recipe(*result.voice.speaker);
    }
    return result;
}

void write_record(int directory, const std::string& key, const Record& record, const VoiceEnrollment::Cancel& cancelled) {
    Json payload{{"version",1},{"owner",owner},{"encoder",encoder},{"fingerprint",record.fingerprint},{"id",record.voice.id}};
    if (record.voice.speaker) {
        const auto values=record.voice.speaker->values();
        payload["vector"]=F32(values.begin(),values.end());
    } else payload["vector"]=nullptr;
    const auto bytes=payload.dump();
    const auto filename=key+".json";
    const auto temp=key+".pending";
    File file(::openat(directory,temp.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600));
    try {
        std::string_view remaining(bytes);
        while (!remaining.empty()) {
            const auto n=::write(file.fd,remaining.data(),remaining.size());
            if (n<0 && errno==EINTR) continue;
            if (n<=0) throw RuntimeError("voice_storage_write_failed");
            remaining.remove_prefix(static_cast<std::size_t>(n));
        }
        if (::fsync(file.fd)!=0) throw RuntimeError("voice_storage_write_failed");
        if (cancelled()) throw VoiceEnrollmentError(409,"voice_enrollment_cancelled");
        if (::renameat(directory,temp.c_str(),directory,filename.c_str())!=0)
            throw RuntimeError("voice_storage_publish_failed");
    } catch (...) {
        ::unlinkat(directory,temp.c_str(),0);
        throw;
    }
    // Publication already committed. A disconnected client can retry with the same key.
    ::fsync(directory);
}

} // namespace

struct VoiceEnrollment::State {
    File directory;
    File lock_file;
    VoiceEncoder encoder;
    std::mutex mutex, enrolling;
    std::map<std::string,Record,std::less<>> records;

    State(const std::filesystem::path& path, const std::filesystem::path& model, const std::filesystem::path& ort)
      : directory(::open(path.c_str(),O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC)),
        lock_file(::openat(directory.fd,".lock",O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK,0600)),
        encoder(model,ort) {
        check_private_file(directory.fd,true);
        check_private_file(lock_file.fd,false);
        if (::flock(lock_file.fd,LOCK_EX|LOCK_NB)!=0) throw RuntimeError("voice_storage_already_in_use");
        for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd/"+std::to_string(directory.fd))) {
            const auto name=entry.path().filename().string();
            const std::string_view key=std::string_view(name).substr(0,32);
            if (!is_hex(key,16)) continue;
            if (std::string_view(name).substr(32)==".pending") {
                if (::unlinkat(directory.fd,name.c_str(),0)!=0) throw RuntimeError("voice_storage_cleanup_failed");
            } else if (std::string_view(name).substr(32)==".json") {
                records.emplace(key,read_record(directory.fd,name));
            }
        }
    }

    auto existing(std::string_view key,std::string_view fingerprint) {
        const auto found=records.find(key);
        if (found!=records.end()) {
            if (found->second.fingerprint!=fingerprint) throw VoiceEnrollmentError(409,"voice_enrollment_conflict");
            if (!found->second.voice.speaker) throw VoiceEnrollmentError(410,"private_voice_deleted");
        }
        return found;
    }
};

VoiceEnrollment::VoiceEnrollment(const std::filesystem::path& directory, const std::filesystem::path& model,
                                 const std::filesystem::path& ort)
    : state_(std::make_unique<State>(directory,model,ort)) {}

VoiceEnrollment::~VoiceEnrollment() = default;

std::vector<PrivateVoice> VoiceEnrollment::list() const {
    std::lock_guard lock(state_->mutex);
    std::vector<PrivateVoice> result;
    for (const auto& [key, record] : state_->records)
        if (record.voice.speaker) result.push_back(record.voice);
    return result;
}

PrivateVoice VoiceEnrollment::enroll(std::string_view key, std::string_view fingerprint, std::string_view wav,
                                    const Cancel& cancelled) {
    if (!is_hex(key,16) || !is_hex(fingerprint,32)) throw VoiceEnrollmentError(400,"invalid_voice_enrollment_key");
    {
        std::lock_guard lock(state_->mutex);
        const auto found=state_->existing(key,fingerprint);
        if (found!=state_->records.end()) return found->second.voice;
    }
    std::unique_lock single(state_->enrolling,std::try_to_lock);
    if (!single.owns_lock()) throw VoiceEnrollmentError(503,"voice_encoder_busy");
    {
        std::lock_guard lock(state_->mutex);
        const auto found=state_->existing(key,fingerprint);
        if (found!=state_->records.end()) return found->second.voice;
        if (std::count_if(state_->records.begin(),state_->records.end(),
                         [](const auto& item){ return bool(item.second.voice.speaker); })>=max_voices)
            throw VoiceEnrollmentError(409,"private_voice_limit");
    }
    if (cancelled()) throw VoiceEnrollmentError(409,"voice_enrollment_cancelled");
    auto speaker=std::make_shared<SpeakerEmbedding>(state_->encoder.extract(wav));
    Record record{std::string(fingerprint),{new_id(),speaker,voice_recipe(*speaker)}};
    std::lock_guard lock(state_->mutex);
    const std::string owned_key(key);
    auto [where, inserted]=state_->records.emplace(owned_key,std::move(record));
    if (!inserted) throw RuntimeError("voice_enrollment_state_error");
    try {
        write_record(state_->directory.fd,owned_key,where->second,cancelled);
    } catch (...) {
        state_->records.erase(where);
        throw;
    }
    return where->second.voice;
}

bool VoiceEnrollment::erase(std::string_view id) {
    if (!valid_id(id)) return false;
    std::lock_guard lock(state_->mutex);
    for (auto& [key, record] : state_->records) {
        if (record.voice.id!=id) continue;
        if (!record.voice.speaker) return true;
        const Record erased{record.fingerprint,{record.voice.id,{}, {}}};
        write_record(state_->directory.fd,key,erased,[]{return false;});
        record.voice.speaker.reset();
        record.voice.recipe.clear();
        return true;
    }
    return false;
}

} // namespace holos
