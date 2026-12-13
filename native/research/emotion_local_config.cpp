#include "emotion_local_config.hpp"
#include "emotion_http.hpp"
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <charconv>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <system_error>

namespace holos::research {
namespace {
namespace fs=std::filesystem;
constexpr std::uint64_t mib=1024*1024, gib=1024*mib;
void affirm(bool ok,const char* diagnostic) { if(!ok)throw BlockError(diagnostic); }
fs::path fixed_file(const fs::path& p) {
    const auto path=p.native();
    affirm(p.is_absolute() && path.size()<4096 && path.find('\0')==path.npos,"emotion_local_requires_absolute_path");
    std::error_code e;
    affirm(fs::canonical(p,e)==p && !e,"emotion_local_noncanonical_or_symlink");
    struct stat mode{};
    affirm(::lstat(p.c_str(),&mode)==0 && S_ISREG(mode.st_mode) && !(mode.st_mode&(S_IWGRP|S_IWOTH)) &&
        (mode.st_uid==0 || mode.st_uid==::geteuid()),"emotion_local_asset_permission");
    // Operators should mount the parent asset directory read-only. Refuse mutable-by-others parent
    // directories at runtime as well (sticky temporary roots only protect owner-controlled children).
    for(auto parent=p.parent_path();!parent.empty()&&parent!=parent.root_path(); parent=parent.parent_path()) {
        struct stat d{};
        affirm(::lstat(parent.c_str(),&d)==0 && S_ISDIR(d.st_mode) &&
               (!(d.st_mode&(S_IWGRP|S_IWOTH)) || (d.st_mode&S_ISVTX)),"emotion_local_parent_permission");
    }
    return p;
}
std::string small_read(const fs::path& p,std::size_t max) {
    std::ifstream file(p,std::ios::binary);
    affirm(file.good(),"emotion_local_file_unreadable");
    std::string out;
    out.resize(max+1);
    file.read(out.data(),out.size());
    const auto n=static_cast<std::size_t>(file.gcount());
    affirm(n>0 && n<=max && file.eof() && !file.bad(),"emotion_local_file_bounds");
    out.resize(n);
    return out;
}
std::uint64_t uint_text(std::string_view raw) {
    std::uint64_t value=0;
    const auto parsed=std::from_chars(raw.data(),raw.data()+raw.size(),value);
    affirm(parsed.ec==std::errc{}&&parsed.ptr==raw.data()+raw.size(),"emotion_local_resource_number");
    return value;
}
std::uint64_t read_limit(const fs::path& path) {
    auto raw=small_read(path,128);
    while(!raw.empty() && (raw.back()=='\n'||raw.back()=='\r'))raw.pop_back();
    return uint_text(raw);
}
std::string self_cgroup() {
    std::istringstream self(small_read("/proc/self/cgroup",8192));
    std::string row,rel;
    while(std::getline(self,row)) if(row.starts_with("0::")) {
        affirm(rel.empty(),"emotion_local_cgroup_invalid");
        rel=row.substr(3);
    }
    return rel;
}
bool owns_single_process_group(const fs::path& exact) {
    std::istringstream process(small_read(exact/"cgroup.procs",1024));
    int id=0,other=0;
    if(!(process>>id)||id!=::getpid()||(process>>other)) return false;
    for(const auto& e:fs::directory_iterator(exact))if(e.is_directory())return false;
    return true;
}
bool string_has_https_terms_source(std::string_view raw) {
    constexpr std::string_view official="https://huggingface.co/";
    return raw.starts_with(official) && raw.size()>official.size() && raw.size()<=512 &&
        raw.find_first_of(" \t\r\n\\@?#")==raw.npos && raw.find('\0')==raw.npos;
}
} // namespace
LocalEmotionManifest open_local_emotion_manifest(const fs::path& file) {
    const auto j=strict_parse(small_read(fixed_file(file),8192));
    shape(j,{"schemaVersion","profile","source","graph","tokenizer","terms","resources"});
    affirm(unsigned_field(j.at("schemaVersion"),1)==1 &&
           (j.at("profile")==local_emotion_profile || j.at("profile")==local_emotion_profile_legacy),
           "emotion_local_manifest_version");
    const auto& source=j.at("source");
    shape(source,{"repository","revision","licenseTag"});
    affirm(source.at("repository")==pinned_f16_source && source.at("revision")==pinned_f16_source_revision &&
           source.at("licenseTag")=="openrail++","emotion_local_source_unverified");
    const auto& graph=j.at("graph");
    shape(graph,{"path","bytes","sha256"});
    affirm(graph.at("bytes").is_number_unsigned() && graph.at("bytes").get<std::uint64_t>()==pinned_f16_graph_bytes &&
           graph.at("sha256")==pinned_f16_graph_sha,"emotion_local_graph_pin");
    const auto& tok=j.at("tokenizer");
    shape(tok,{"path","sha256"});
    affirm(tok.at("sha256")==pinned_f16_tokenizer_sha,"emotion_local_tokenizer_pin");
    const auto& terms=j.at("terms");
    shape(terms,{"path","sha256","sourceUrl","operatorReviewedExactTermsForLocalUse"});
    affirm(terms.at("operatorReviewedExactTermsForLocalUse").is_boolean() &&
           terms.at("operatorReviewedExactTermsForLocalUse").get<bool>() &&
           string_has_https_terms_source(terms.at("sourceUrl").get_ref<const std::string&>()),
           "emotion_local_terms_review_required");
    // This validates a local integrity record and explicit review assertion, not legal authority.
    // No request is made to sourceUrl; no unresolved or empty terms are provisioned in this repository.
    const auto terms_bytes=small_read(fixed_file(terms.at("path").get<std::string>()),1024*1024);
    affirm(terms_bytes.size()>=128 && sha256(terms_bytes)==from_hex(terms.at("sha256").get_ref<const std::string&>()),
           "emotion_local_terms_integrity");
    const auto& resources=j.at("resources");
    shape(resources,{"memoryMaxMiB","maxCpuMilli"});
    const auto memory=unsigned_field(resources.at("memoryMaxMiB"),6144);
    const auto cpu=unsigned_field(resources.at("maxCpuMilli"),2000);
    affirm(memory>=4096 && cpu>=750,"emotion_local_resource_policy");
    const auto gp=fixed_file(graph.at("path").get<std::string>()), tp=fixed_file(tok.at("path").get<std::string>());
    affirm(gp!=tp && fs::file_size(gp)==pinned_f16_graph_bytes && fs::file_size(tp)>=1'000'000 &&
           fs::file_size(tp)<32'000'000,"emotion_local_asset_size");
    return {gp,tp,memory*mib,cpu};
}
LocalEmotionResources::LocalEmotionResources(fs::path cgroup,fs::path meminfo,
                                             std::uint64_t expected_memory_max,unsigned max_cpu_milli)
  :cgroup_(std::move(cgroup)),meminfo_(std::move(meminfo)),memory_max_(expected_memory_max),cpu_milli_(max_cpu_milli) {
    affirm(memory_max_>=4096*mib && memory_max_<=6144*mib && cpu_milli_>=750&&cpu_milli_<=2000,
           "emotion_local_resource_policy");
}
LocalEmotionResources LocalEmotionResources::open_system(const LocalEmotionManifest& m) {
    auto rel=self_cgroup();
    fs::path child(rel);
    affirm(child.is_absolute() && child!=child.root_path() && child.lexically_normal()==child &&
           child.native().find('\0')==std::string::npos,"emotion_local_dedicated_cgroup_required");
    auto root=fs::path("/sys/fs/cgroup");
    auto p=(root/child.relative_path()).lexically_normal();
    std::error_code e;
    affirm(fs::canonical(p,e)==p && !e,"emotion_local_cgroup_invalid");
    affirm(owns_single_process_group(p),"emotion_local_dedicated_cgroup_required");
    LocalEmotionResources verified(p,"/proc/meminfo",m.memory_max_bytes,m.cpu_quota_milli);
    verified.expected_system_cgroup_=std::move(rel);
    return verified;
}
bool LocalEmotionResources::check(bool startup) const {
    if(!expected_system_cgroup_.empty() &&
       (self_cgroup()!=expected_system_cgroup_||!owns_single_process_group(cgroup_))) return false;
    if (read_limit(cgroup_/"memory.max")!=memory_max_ || read_limit(cgroup_/"memory.swap.max")!=0)
        return false;
    const auto tasks=read_limit(cgroup_/"pids.max");
    if(tasks<8||tasks>64)return false;
    std::istringstream q(small_read(cgroup_/"cpu.max",128));
    std::string quota,period,extra;
    if(!(q>>quota>>period)||(q>>extra))return false;
    const auto limit=uint_text(quota), width=uint_text(period);
    if(!width||width>1'000'000||limit>3'000'000||limit*1000<width*750||limit*1000>width*cpu_milli_)
        return false;
    auto used=read_limit(cgroup_/"memory.current");
    const auto spare=startup?3200*mib:512*mib;
    if(used>memory_max_-spare)return false;
    std::istringstream host(small_read(meminfo_,16384));
    std::string row;
    bool enough=false;
    while(std::getline(host,row))if(row.starts_with("MemAvailable:")) {
        std::istringstream v(row.substr(13));std::uint64_t n=0;std::string unit;
        enough=v>>n>>unit && unit=="kB" && n>=(startup?7:4)*(gib/1024);
        break;
    }
    std::istringstream events(small_read(cgroup_/"memory.events",2048));
    std::string key;
    std::uint64_t n=0;
    bool oomKnown=false;
    while(events>>key>>n) {
        if((key=="oom"||key=="oom_kill")&&n)return false;
        if(key=="oom_kill")oomKnown=true;
    }
    return enough&&oomKnown;
}
void LocalEmotionResources::require_before_load() const {
    affirm(check(true),"emotion_local_resource_guard_not_ready");
}
bool LocalEmotionResources::still_safe() const noexcept {
    try{return check(false);}catch(...){return false;}
}
} // namespace holos::research
