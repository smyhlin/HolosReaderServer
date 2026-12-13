#pragma once
#include "emotion_block.hpp"
#include <filesystem>
#include <cstdint>

namespace holos::research {
inline constexpr std::string_view local_emotion_profile="operator-local-f16-v2";
inline constexpr std::string_view local_emotion_profile_legacy="operator-local-f16-v1";
struct LocalEmotionManifest {
    std::filesystem::path graph,tokenizer;
    std::uint64_t memory_max_bytes=0;
    unsigned cpu_quota_milli=0;
};
LocalEmotionManifest open_local_emotion_manifest(const std::filesystem::path& path);

// Read-only Linux cgroup v2 policy. open_system() is the only executable entry;
// tests can exercise sample files without changing or entering real cgroups.
class LocalEmotionResources {
public:
    LocalEmotionResources(std::filesystem::path cgroup,std::filesystem::path meminfo,
                          std::uint64_t expected_memory_max,unsigned max_cpu_milli);
    static LocalEmotionResources open_system(const LocalEmotionManifest&);
    void require_before_load() const;
    bool still_safe() const noexcept;
private:
    std::filesystem::path cgroup_,meminfo_;
    std::uint64_t memory_max_;
    unsigned cpu_milli_;
    std::string expected_system_cgroup_;
    bool check(bool startup) const;
};
} // namespace holos::research
