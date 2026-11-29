#include "emotion_http.hpp"
#include "emotion_local_config.hpp"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <unistd.h>

namespace fs=std::filesystem;
using namespace holos::research;
void must(bool condition,const char* why) {if(!condition)throw std::runtime_error(why);}
template<class F> void reject(F fn,const char* why) {
    try {fn();} catch(...){return;}
    throw std::runtime_error(why);
}
void write(const fs::path& p,std::string_view value) {
    std::ofstream file(p,std::ios::binary);file<<value;file.close();must(file.good(),"fixture_write");
}
struct Fixture {
    fs::path path;
    Fixture(){
        auto t=(fs::temp_directory_path()/"holos-local-policy-XXXXXX").string();
        must(mkdtemp(t.data())!=nullptr,"mkdtemp");
        path=fs::canonical(t);
    }
    ~Fixture(){std::error_code ignored;fs::remove_all(path,ignored);}
};
int main(int argc,char** argv) try {
    if(argc==2 && std::string_view(argv[1])=="--check-own-real-cgroup-without-assets") {
        LocalEmotionManifest m;m.memory_max_bytes=5120ULL*1024*1024;m.cpu_quota_milli=1000;
        const auto policy=LocalEmotionResources::open_system(m);
        policy.require_before_load();
        must(policy.still_safe(),"actual_dedicated_cgroup_not_ready");
        std::cout<<"Actual dedicated cgroup limits/membership checked without a model or listener: PASS\n";
        return 0;
    }
    if(argc!=1) return 2;
    Fixture f;
    auto p=f.path;
    const auto graph=p/"local-sparse-test-not-actual-model.onnx";
    const auto tokenizer=p/"mock-tokenizer.json";
    const auto terms=p/"test-terms-not-authoritative.txt";
    const auto mock_terms=std::string(140,'x');
    write(graph,"NOT A GRAPH, ONLY MANIFEST METADATA TEST");
    fs::resize_file(graph,pinned_f16_graph_bytes);
    write(tokenizer,"NOT A TOKENIZER");
    fs::resize_file(tokenizer,1'100'000);
    write(terms,mock_terms);
    const auto path=p/"local.json";
    Json config{{"schemaVersion",1},{"profile","operator-local-f16-v1"},
        {"source",{{"repository",pinned_f16_source},{"revision",pinned_f16_source_revision},{"licenseTag","openrail++"}}},
        {"graph",{{"path",graph.string()},{"bytes",pinned_f16_graph_bytes},{"sha256",pinned_f16_graph_sha}}},
        {"tokenizer",{{"path",tokenizer.string()},{"sha256",pinned_f16_tokenizer_sha}}},
        {"terms",{{"path",terms.string()},{"sha256",sha256(mock_terms).hex()},
                   {"sourceUrl","https://huggingface.co/example/mock-terms-not-a-real-asset"},
                   {"operatorReviewedExactTermsForLocalUse",true}}},
        {"resources",{{"memoryMaxMiB",5120},{"maxCpuMilli",1000}}}};
    auto cfg=[&](const Json& j){write(path,j.dump());return open_local_emotion_manifest(path);};
    auto parsed=cfg(config);
    must(parsed.graph==graph && parsed.tokenizer==tokenizer && parsed.memory_max_bytes==5120ULL*1024*1024&&
         parsed.cpu_quota_milli==1000,"metadata_parse_or_pins");
    // Metadata alone is not model qualification. Files above are sparse fakes; no normal binary or
    // runtime ever loads them, and this result contains no capability or authorization.
    auto altered=config;
    altered["terms"]["operatorReviewedExactTermsForLocalUse"]=false;
    reject([&]{(void)cfg(altered);},"unreviewed_terms_accepted");
    altered=config;altered["terms"]["sourceUrl"]="http://localhost/terms";
    reject([&]{(void)cfg(altered);},"bad_provenance_url_accepted");
    altered=config;altered["graph"]["sha256"]=std::string(64,'0');
    reject([&]{(void)cfg(altered);},"nonpinned_model_hash_accepted");
    altered=config;altered["tokenizer"]["sha256"]=std::string(64,'a');
    reject([&]{(void)cfg(altered);},"nonpinned_tokenizer_hash_accepted");
    altered=config;altered["source"]["revision"]="main";
    reject([&]{(void)cfg(altered);},"floating_source_accepted");
    altered=config;altered["resources"]["memoryMaxMiB"]=32768;
    reject([&]{(void)cfg(altered);},"unbounded_memory_accepted");
    altered=config;altered["resources"]["maxCpuMilli"]=0;
    reject([&]{(void)cfg(altered);},"bad_cpu_quota_accepted");
    altered=config;altered["graph"]["url"]="https://example.test/model";
    reject([&]{(void)cfg(altered);},"foreign_download_field_accepted");
    altered=config;altered["graph"]["path"]="relative.onnx";
    reject([&]{(void)cfg(altered);},"relative_path_accepted");
    fs::create_symlink(graph,p/"graph-link");
    altered=config;altered["graph"]["path"]=(p/"graph-link").string();
    reject([&]{(void)cfg(altered);},"symlink_path_accepted");
    fs::permissions(terms,fs::perms::group_write,fs::perm_options::add);
    reject([&]{(void)cfg(config);},"group_write_accepted");
    fs::permissions(terms,fs::perms::group_write,fs::perm_options::remove);
    write(terms,std::string(140,'y'));
    reject([&]{(void)cfg(config);},"changed_terms_hash_accepted");
    write(terms,mock_terms);
    write(path,config.dump().substr(0,config.dump().size()-1)+",\"schemaVersion\":1}");
    reject([&]{(void)open_local_emotion_manifest(path);},"duplicate_json_accepted");
    reject([&]{(void)open_local_emotion_manifest("relative.json");},"relative_manifest_accepted");

    const auto cg=p/"mock-kernel";
    fs::create_directory(cg);
    const auto mi=p/"meminfo";
    write(cg/"memory.max","5368709120\n");
    write(cg/"memory.swap.max","0\n");
    write(cg/"memory.current","251658240\n");
    write(cg/"cpu.max","100000 100000\n");
    write(cg/"pids.max","32\n");
    write(cg/"memory.events","low 0\nhigh 0\nmax 0\noom 0\noom_kill 0\noom_group_kill 0\n");
    write(mi,"MemTotal: 40000000 kB\nMemAvailable: 8000000 kB\n");
    auto outside=LocalEmotionResources(cg,mi,parsed.memory_max_bytes,parsed.cpu_quota_milli);
    outside.require_before_load();
    must(outside.still_safe(),"owned_resource_fixture_failed");
    write(cg/"memory.current","3206000000\n");
    reject([&]{outside.require_before_load();},"startup_capacity_not_enforced");
    must(outside.still_safe(),"current_safe_resources_rejected");
    write(cg/"memory.current","5100000000\n");
    must(!outside.still_safe(),"runtime_memory_pressure_accepted");
    write(cg/"memory.current","251658240\n");
    write(cg/"cpu.max","max 100000\n");
    must(!outside.still_safe(),"runtime_cpu_quota_unbounded");
    write(cg/"cpu.max","100000 100000\n");
    write(cg/"memory.swap.max","1024\n");
    must(!outside.still_safe(),"runtime_swap_allowed");
    write(cg/"memory.swap.max","0\n");
    write(cg/"pids.max","max\n");
    must(!outside.still_safe(),"runtime_tasks_unbounded");
    write(cg/"pids.max","32\n");
    write(cg/"memory.events","oom 1\noom_kill 1\n");
    must(!outside.still_safe(),"runtime_oom_not_fail_closed");
    write(cg/"memory.events","oom 0\noom_kill 0\n");
    write(mi,"MemTotal: 40000000 kB\nMemAvailable: 1000000 kB\n");
    must(!outside.still_safe(),"runtime_host_memory_floor_ignored");
    write(mi,"MemTotal: 40000000 kB\nMemAvailable: 8000000 kB\n");
    fs::remove(cg/"memory.max");
    must(!outside.still_safe(),"missing_cgroup_file_not_fail_closed");

    const auto recipe=profile_recipe(experiment_voices);
    const auto lab=emotion_descriptor(recipe,false);
    const auto local=emotion_descriptor(recipe,true);
    must(local.at("profile")=="operator-local-f16-v1" && local.at("scope")=="reader-prepared-block"&&
         local.at("modelPrecision")=="float16" && local.at("qualityLimitations")==Json::array({"anger","disgust","surprise"})&&
         !local.contains("experimental"),"operator_capabilities_wrong_metadata");
    auto inner=local;
    inner.erase("profile");inner.erase("scope");inner.erase("modelPrecision");inner.erase("qualityLimitations");
    auto before=lab;before.erase("experimental");
    must(inner==before && lab.at("experimental")==true,"lab_to_local_common_wire_changed");
    std::cout<<"local config, pinned metadata, untrusted paths, bounded-resource admission/loss, and exact capability schema: PASS\n";
    return 0;
} catch(const std::exception& e){std::cerr<<e.what()<<"\n";return 1;}
