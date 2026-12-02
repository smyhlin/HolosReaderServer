#include "frontend.hpp"
#include "holos/gateway.hpp"
#include "holos/library_search.hpp"
#include "holos/opds_catalog.hpp"
#include "holos/owner_store.hpp"
#include "holos/sync_store.hpp"
#include "holos/dictionary_service.hpp"
#ifdef HOLOS_CONTEXTUAL_STRESS
#include "holos/contextual_stress.hpp"
#endif
#include "holos/flashsr.hpp"
#include "holos/ort_cpu.hpp"
#include "holos/speech.hpp"
#include "holos/voice_enrollment.hpp"
#include "holos/triton.hpp"
#include "holos/supertonic.hpp"
#ifdef HOLOS_EXPERIMENTAL_EMOTION
#include "emotion_http.hpp"
#endif
#ifdef HOLOS_OPERATOR_LOCAL_EMOTION
#include "emotion_local_config.hpp"
#include <optional>
#endif

#include <arpa/inet.h>
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <ifaddrs.h>
#include <net/if.h>
#include <memory>
#include <pthread.h>
#include <string>
#include <thread>

namespace {
std::string env(const char* key,std::string_view def={}) {
    if (const auto* value=std::getenv(key)) return value;
    return std::string(def);
}
unsigned number(std::string_view raw,unsigned min,unsigned max) {
    unsigned value=0;
    const auto r=std::from_chars(raw.data(),raw.data()+raw.size(),value);
    if(r.ec!=std::errc{}||r.ptr!=raw.data()+raw.size()||value<min||value>max)
        throw holos::RuntimeError("invalid_number");
    return value;
}
void validate_private_lan_bind(const std::string& address) {
    in_addr ipv4{};
    in6_addr ipv6{};
    int family;
    if (inet_pton(AF_INET, address.c_str(), &ipv4) == 1) {
        family = AF_INET;
        const auto ip = ntohl(ipv4.s_addr);
        if ((ip & 0xff000000U) != 0x0a000000U && (ip & 0xfff00000U) != 0xac100000U &&
            (ip & 0xffff0000U) != 0xc0a80000U)
            throw holos::RuntimeError("private_lan_http_requires_rfc1918_or_ula");
    } else if (inet_pton(AF_INET6, address.c_str(), &ipv6) == 1 && ipv6.s6_addr[0] == 0xfd) {
        family = AF_INET6;
    } else throw holos::RuntimeError("private_lan_http_requires_rfc1918_or_ula");
    ifaddrs* interfaces = nullptr;
    if (getifaddrs(&interfaces) != 0) throw holos::RuntimeError("private_lan_http_interface_check_failed");
    std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> entries(interfaces, freeifaddrs);
    unsigned matches = 0;
    bool lan_interface = false;
    for (auto* entry = interfaces; entry; entry = entry->ifa_next) {
        if (!entry->ifa_addr || entry->ifa_addr->sa_family != family) continue;
        const bool same = family == AF_INET
            ? reinterpret_cast<const sockaddr_in*>(entry->ifa_addr)->sin_addr.s_addr == ipv4.s_addr
            : std::memcmp(&reinterpret_cast<const sockaddr_in6*>(entry->ifa_addr)->sin6_addr, &ipv6, sizeof(ipv6)) == 0;
        if (!same) continue;
        ++matches;
        const auto flags = entry->ifa_flags;
        lan_interface = (flags & (IFF_UP | IFF_MULTICAST)) == (IFF_UP | IFF_MULTICAST) &&
                        !(flags & (IFF_LOOPBACK | IFF_POINTOPOINT));
    }
    if (matches != 1 || !lan_interface) throw holos::RuntimeError("private_lan_http_requires_assigned_lan_interface");
}
class HolosEngine final: public holos::Engine {
    std::shared_ptr<holos::SpeechModel> model_;
    holos::HolosPreset preset_;
    std::shared_ptr<const holos::SpeakerEmbedding> speaker_;
    std::shared_ptr<holos::FlashSr> flash_;
    std::string_view backend_;
    bool stress_;
    std::string voice_id_, recipe_id_;
public:
    HolosEngine(std::shared_ptr<holos::SpeechModel> model,holos::HolosPreset preset,std::string_view backend,bool stress,
                std::shared_ptr<holos::FlashSr> flash={},bool long_phrases=false,bool int8=false)
      :model_(std::move(model)),preset_(preset),flash_(std::move(flash)),backend_(backend),stress_(stress) {
        const auto name=preset==holos::HolosPreset::haska ? std::string("haska")
            : "speaker"+std::to_string(static_cast<int>(preset));
        voice_id_=preset==holos::HolosPreset::speaker84 ? std::string(holos::voice_id) : "holos-uk-"+name;
        recipe_id_=std::string(int8 ? "holos-int8-" : "holos-fp32-")+name;
        (void)long_phrases;
        if (flash_) recipe_id_+="-flashsr-pcm16-r3";
        else {
            if (backend_=="triton-ort") recipe_id_+="-triton";
            if (stress_) recipe_id_+="-stress";
            recipe_id_+="-r4";
        }
        tag_cuda_recipe();
    }
    HolosEngine(std::shared_ptr<holos::SpeechModel> model,const holos::PrivateVoice& voice,
                std::string_view backend,std::shared_ptr<holos::FlashSr> flash,bool long_phrases)
        : model_(std::move(model)),preset_(holos::HolosPreset::speaker84),speaker_(voice.speaker),
          flash_(std::move(flash)),backend_(backend),stress_(false),voice_id_(voice.id),recipe_id_(voice.recipe) {
        (void)long_phrases;
        if (backend_=="ort-cpu") {
            if (flash_) recipe_id_+="-flash-fp32-r3";
            else recipe_id_+="-fp32-r4";
        } else {
            // A private recipe already includes its 64-digit vector digest.
            // Leave room for the mixed PCM suffix within Reader's 96-byte cap.
            recipe_id_+=backend_=="triton-ort-cuda-batch" ? "-cub" : "-cu";
            recipe_id_+=flash_ ? "48-r3" : "24-r4";
        }
    }
    int rate() const noexcept override { return flash_ ? holos::FlashSr::output_rate : holos::sample_rate; }
    std::string_view model_id() const noexcept override { return "holos-tts"; }
    std::string_view voice() const noexcept override { return voice_id_; }
    std::string_view recipe() const noexcept override { return recipe_id_; }
    std::string_view backend() const noexcept override {return backend_;}
    std::string_view offline_timing_granularity() const noexcept override { return "sentence"; }
    bool supports_prepared_text() const noexcept override { return true; }
    bool valid_prepared_text(std::string_view text) const override {
        return !holos::frontend::has_literal_digits(text);
    }
    holos::EngineResult synthesize(std::string_view text,float speed,holos::PcmSink& sink) override {
        return render(text,speed,sink,false);
    }
    holos::EngineResult synthesize_prepared(std::string_view text,float speed,holos::PcmSink& sink) override {
        return render(text,speed,sink,true);
    }
private:
    void tag_cuda_recipe() {
        if (backend_=="triton-ort-cuda") recipe_id_+="-triton-cuda";
        if (backend_=="triton-ort-cuda-batch") recipe_id_+="-triton-cuda-batch";
    }
    holos::EngineResult render(std::string_view text,float speed,holos::PcmSink& sink,bool prepared) {
        try {
            auto cancelled=[&]{return sink.cancelled();};
            const auto out_rate = static_cast<std::uint64_t>(rate());
            auto on_span = [&](std::size_t u16_start, std::size_t u16_end,
                               std::uint64_t start_24k, std::uint64_t end_24k) {
                const auto scale = [&](std::uint64_t f) -> std::uint64_t {
                    return out_rate == static_cast<std::uint64_t>(holos::sample_rate)
                        ? f
                        : (f * out_rate) / static_cast<std::uint64_t>(holos::sample_rate);
                };
                sink.emit_span(holos::TimingSpan{u16_start, u16_end, scale(start_24k), scale(end_24k)});
            };
            if (flash_) {
                if (!prepared) return holos::EngineResult::failed;
                holos::FlashSrPcmStream stream(*flash_,cancelled,[&](auto samples){return sink.send(samples);});
                model_->render_float(text,speed,cancelled,[&](auto samples){return stream.push(samples);},
                                     true,preset_,speaker_.get(),on_span);
                if (!stream.finish() && !cancelled()) return holos::EngineResult::failed;
            } else {
                model_->render(text,speed,cancelled,
                               [&](const auto samples){return sink.send(samples);},
                               prepared,preset_,speaker_.get(),on_span);
            }
            return sink.cancelled()?holos::EngineResult::cancelled:holos::EngineResult::completed;
        } catch(...) {
            return holos::EngineResult::failed;
        }
    }
public:
    void probe(bool report) {
        std::size_t total=0;
        bool has_wave=false;
        auto start=std::chrono::steady_clock::now();
        double first_ms=0;
        constexpr std::string_view probe_text="Приві́т! Це переві́рка украї́нського озву́чення. Насту́пний абза́ц чита́ється пі́сля пе́ршого.";
        auto record=[&](std::span<const std::int16_t> s) {
            if(!total) first_ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
            total+=s.size();
            for(const auto x:s) if(x<-10||x>10) has_wave=true;
            return true;
        };
        if (flash_) {
            holos::FlashSrPcmStream stream(*flash_,[]{return false;},record);
            model_->render_float(probe_text,1.f,[]{return false;},[&](auto samples){return stream.push(samples);},true,preset_,speaker_.get());
            if (!stream.finish()) throw holos::RuntimeError("flashsr_probe_failed");
        } else model_->render(probe_text,1.f,[]{return false;},record,true,preset_);
        if(!has_wave || total<static_cast<std::size_t>(rate())) throw holos::RuntimeError("synthesis_probe_failed");
        if(report) {
            const auto completion=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
            std::cout<<"{\"backend\":\""<<backend()<<"\",\"sample_rate\":"<<rate()<<",\"samples\":"<<total
                     <<",\"first_pcm_ms\":"<<first_ms<<",\"completion_ms\":"<<completion<<"}\n";
        }
    }
};
}

int main(int argc,char** argv) {
    try {
        std::string asset=env("HOLOS_ASSETS","models/onnx"), lib=env("HOLOS_ORT_LIBRARY","/opt/onnxruntime/lib/libonnxruntime.so");
        std::string bind=env("HOLOS_BIND","127.0.0.1"),tokenfile=env("HOLOS_TOKEN_FILE"),
            ownersfile=env("HOLOS_OWNERS_FILE"),
            migrate_voice_store, migrate_owner=std::string(holos::default_single_owner_id),
            port=env("HOLOS_PORT","8787"), backend=env("HOLOS_BACKEND","cpu"),
            threads=env("HOLOS_THREADS","4"), triton_url=env("HOLOS_TRITON_URL"),
            triton_decoder_batch=env("HOLOS_TRITON_DECODER_BATCH","1"),
            opds_library_dir=env("HOLOS_OPDS_LIBRARY_DIR"),
            sync_state_dir=env("HOLOS_SYNC_STATE_DIR"),
            search_store_dir=env("HOLOS_SEARCH_STORE"),
            dictionary_dir=env("HOLOS_DICTIONARY_DIR");
        bool probe=false, stress=env("HOLOS_STRESS","0")=="1", private_lan_http=false,
             adaptive=env("HOLOS_ADAPTIVE_VOICES","0")=="1", flashsr=env("HOLOS_FLASHSR","0")=="1",
             timing_diagnostics=env("HOLOS_TIMING_DIAGNOSTICS","0")=="1",
             openai_speech_adapter=env("HOLOS_OPENAI_SPEECH_ADAPTER","0")=="1",
             warmup=env("HOLOS_WARMUP","1")!="0",
             annotation_indexing=env("HOLOS_ANNOTATION_INDEXING","1")!="0";
        std::string memory_budget_mb=env("HOLOS_MEMORY_BUDGET_MB","0");
#if defined(HOLOS_OPERATOR_LOCAL_EMOTION)
        std::string emotion_manifest;
#endif
#ifdef HOLOS_CONTEXTUAL_STRESS
        std::string contextual_manifest;
#endif
        bool all_voices=env("HOLOS_ALL_VOICES","0")=="1";
        for(int i=1;i<argc;++i) {
            const std::string_view arg=argv[i];
            if(arg=="--help") {
                std::cout<<"holos-reader-server [--assets path] [--ort-library so] [--bind IP] [--port n]"
                         <<" [--token-file path | --owners-file path] [--threads n] [--backend cpu|triton|triton-cuda]"
                         <<" [--triton-url http://host:8000] [--triton-decoder-batch 1..8] [--stress] [--probe]"
                         <<" [--allow-private-lan-http] [--adaptive-voices] [--all-holos-voices] [--flashsr]"
                         <<" [--opds-library-dir path] [--sync-state-dir path] [--search-store path] [--disable-annotation-indexing]"
                         <<" [--openai-speech-adapter] [--no-warmup] [--memory-budget-mb n]"
                         <<" [--migrate-voice-store dir [--migrate-owner id]]\n";
#if defined(HOLOS_OPERATOR_LOCAL_EMOTION)
                std::cout<<"Operator-local bounded profile (off by default): --local-emotion-manifest absolute_path\n";
#endif
#ifdef HOLOS_CONTEXTUAL_STRESS
                std::cout<<"Optional Contextual Stress: --contextual-stress-manifest absolute_path\n";
#endif
                return 0;
            }
            if(arg=="--probe") {probe=true;continue;}
            if(arg=="--flashsr") {flashsr=true;continue;}
            if(arg=="--all-holos-voices") {all_voices=true;continue;}
            if(arg=="--adaptive-voices") {adaptive=true;continue;}
            if(arg=="--stress") {stress=true;continue;}
            if(arg=="--allow-private-lan-http") {private_lan_http=true;continue;}
            if(arg=="--timing-diagnostics") {timing_diagnostics=true;continue;}
            if(arg=="--openai-speech-adapter") {openai_speech_adapter=true;continue;}
            if(arg=="--no-warmup") {warmup=false;continue;}
            if(arg=="--disable-annotation-indexing") {annotation_indexing=false;continue;}
            if(i+1>=argc) throw holos::RuntimeError("argument_requires_value");
            const std::string_view value=argv[++i];
            if(arg=="--assets") asset=value;
            else if(arg=="--ort-library") lib=value;
            else if(arg=="--bind") bind=value;
            else if(arg=="--port") port=value;
            else if(arg=="--token-file") tokenfile=value;
            else if(arg=="--owners-file") ownersfile=value;
            else if(arg=="--migrate-voice-store") migrate_voice_store=value;
            else if(arg=="--migrate-owner") migrate_owner=value;
            else if(arg=="--threads") threads=value;
            else if(arg=="--backend") backend=value;
            else if(arg=="--triton-url") triton_url=value;
            else if(arg=="--triton-decoder-batch") triton_decoder_batch=value;
            else if(arg=="--opds-library-dir") opds_library_dir=value;
            else if(arg=="--sync-state-dir") sync_state_dir=value;
            else if(arg=="--search-store") search_store_dir=value;
            else if(arg=="--dictionary-dir") dictionary_dir=value;
            else if(arg=="--memory-budget-mb") memory_budget_mb=value;
#if defined(HOLOS_OPERATOR_LOCAL_EMOTION)
            else if(arg=="--local-emotion-manifest") {
                if(!emotion_manifest.empty()||value.empty()) throw holos::RuntimeError("invalid_emotion_local_manifest_argument");
                emotion_manifest=value;
            }
#endif
#ifdef HOLOS_CONTEXTUAL_STRESS
            else if (arg=="--contextual-stress-manifest") {
                if (!contextual_manifest.empty() || value.empty())
                    throw holos::RuntimeError("contextual_manifest_argument_invalid");
                contextual_manifest=value;
            }
#endif
            else throw holos::RuntimeError("unknown_argument");
        }
        if (!migrate_voice_store.empty()) {
            const auto report = holos::migrate_single_owner_voice_store(migrate_voice_store, migrate_owner);
            std::cout << "{\"targetOwnerId\":\"" << report.target_owner_id
                      << "\",\"migratedRecords\":" << report.migrated_records
                      << ",\"skippedAlreadyMigrated\":" << report.skipped_already_migrated << "}\n";
            return 0;
        }
        adaptive=adaptive||all_voices;
        sigset_t stop_signals;
        sigemptyset(&stop_signals); sigaddset(&stop_signals,SIGINT); sigaddset(&stop_signals,SIGTERM);
        pthread_sigmask(SIG_BLOCK,&stop_signals,nullptr);

        std::string token=env("HOLOS_TOKEN");
        std::shared_ptr<holos::OwnerRegistry> owners_registry;
        if (!ownersfile.empty()) {
            if (!tokenfile.empty() || std::getenv("HOLOS_TOKEN"))
                throw holos::RuntimeError("multiple_token_sources");
            owners_registry = holos::OwnerRegistry::from_file(ownersfile);
        } else if(!tokenfile.empty()) {
            if(std::getenv("HOLOS_TOKEN")) throw holos::RuntimeError("multiple_token_sources");
            auto file=std::ifstream(tokenfile,std::ios::binary);
            if(!file) throw holos::RuntimeError("token_file_unreadable");
            char buf[260];
            file.read(buf,sizeof(buf));
            if(!file.eof()) throw holos::RuntimeError("invalid_token_file");
            token.assign(buf,static_cast<std::size_t>(file.gcount()));
            while(!token.empty()&&(token.back()=='\n'||token.back()=='\r')) token.pop_back();
        }
        const bool has_auth = !token.empty() || static_cast<bool>(owners_registry);
        const bool has_file_auth = (!tokenfile.empty() && !token.empty()) || (!ownersfile.empty() && static_cast<bool>(owners_registry));
        const auto thread_count=number(threads,1,8);
        const auto gpu=backend=="triton-cuda";
        const auto decoder_batch=number(triton_decoder_batch,1,8);
        if (!gpu && decoder_batch!=1) throw holos::RuntimeError("decoder_batch_requires_triton_cuda");
        const bool prepared_backend=backend=="cpu" || gpu;
        const auto cuda_backend=decoder_batch>1 ? "triton-ort-cuda-batch" : "triton-ort-cuda";
        const std::string_view live_backend=gpu ? cuda_backend : backend=="triton" ? "triton-ort" : "ort-cpu";
        const std::string_view save_backend=gpu ? cuda_backend : "ort-cpu";
        const auto listen_port=static_cast<std::uint16_t>(number(port,0,65535));
        if (private_lan_http) {
            if (!has_auth || listen_port==0)
                throw holos::RuntimeError("private_lan_http_requires_token_and_explicit_port");
            validate_private_lan_bind(bind);
        } else {
            in6_addr ipv6{};
            if (inet_pton(AF_INET6, bind.c_str(), &ipv6) == 1 && !IN6_IS_ADDR_LOOPBACK(&ipv6))
                throw holos::RuntimeError("non_loopback_ipv6_requires_private_lan_http_opt_in");
        }
        std::shared_ptr<holos::Engine> engine, offline;
        bool jobs=env("HOLOS_OFFLINE","0")=="1";
        if(jobs && !has_auth) throw holos::RuntimeError("offline_token_required");
        auto model=env("HOLOS_MODEL","holos");
        const auto supertonic_assets=env("HOLOS_SUPERTONIC_ASSETS");
        if (!supertonic_assets.empty() && (model!="holos" || !adaptive || !jobs))
            throw holos::RuntimeError("supertonic_catalog_requires_adaptive_holos_with_jobs");
#if defined(HOLOS_OPERATOR_LOCAL_EMOTION)
        std::optional<holos::research::LocalEmotionManifest> local_emotion;
        std::optional<holos::research::LocalEmotionResources> emotion_resources;
        if(!emotion_manifest.empty()) {
            try {
                if(!has_file_auth||private_lan_http||(bind!="127.0.0.1"&&bind!="::1")||
                   model!="holos"||backend!="cpu"||stress||flashsr||!jobs||!adaptive||all_voices||probe||thread_count!=1)
                    throw holos::research::BlockError("emotion_local_requires_loopback_auth_holos_cpu_prepared_jobs");
                local_emotion=holos::research::open_local_emotion_manifest(emotion_manifest);
                emotion_resources=holos::research::LocalEmotionResources::open_system(*local_emotion);
                emotion_resources->require_before_load();
            } catch(const holos::research::BlockError& e) {
                local_emotion.reset();
                emotion_resources.reset();
                std::cerr<<"Emotion Pacing unavailable: "<<e.what()<<"\n";
            } catch(...) {
                local_emotion.reset();
                emotion_resources.reset();
                std::cerr<<"Emotion Pacing unavailable: invalid configuration or resource guard\n";
            }
        }
#endif
        holos::AdaptiveEngines catalog;
        holos::AudioAddonEngines addons;
        addons.owners = owners_registry;
        addons.timing_diagnostics = timing_diagnostics;
        addons.openai_speech_adapter = openai_speech_adapter;
        if (!opds_library_dir.empty()) {
            addons.opds_catalog = std::make_shared<holos::OpdsCatalog>(opds_library_dir);
        }
        if (!sync_state_dir.empty()) {
            if (!has_auth) throw holos::RuntimeError("sync_token_required");
            addons.sync_store = std::make_shared<holos::SyncStore>(sync_state_dir);
        }
        if (!search_store_dir.empty()) {
            if (!has_auth) throw holos::RuntimeError("search_store_requires_auth");
            addons.search_store = std::make_shared<holos::LibrarySearchStore>(search_store_dir, annotation_indexing);
        }
        if (!dictionary_dir.empty()) {
            if (!has_auth) throw holos::RuntimeError("dictionary_requires_auth");
            addons.dictionary_service = std::make_shared<holos::DictionaryService>(dictionary_dir);
        }
#if defined(HOLOS_OPERATOR_LOCAL_EMOTION)
        const auto pacing_assets=env("HOLOS_EMOTION_ASSETS");
        if (!pacing_assets.empty()) {
            try {
                if (!has_file_auth || private_lan_http ||
                    (bind!="127.0.0.1" && bind!="::1") || !jobs || probe)
                    throw holos::research::BlockError("paragraph_pacing_requires_loopback_and_auth");
                addons.paragraph_pacing=std::make_shared<holos::research::ParagraphPacing>(pacing_assets,lib);
            } catch (const holos::research::BlockError& error) {
                std::cerr<<"Emotion Pacing unavailable: "<<error.what()<<"\n";
            } catch (...) {
                std::cerr<<"Emotion Pacing unavailable: classifier startup failed\n";
            }
        }
#endif
        const bool holos_int8 = (model == "holos-int8");
        const bool is_holos = (model == "holos" || holos_int8);
        const auto budget_mb = number(memory_budget_mb, 0, 1024 * 1024);
        const std::uint64_t memory_budget_bytes = static_cast<std::uint64_t>(budget_mb) * 1024ULL * 1024ULL;
        const auto init_started_at = std::chrono::steady_clock::now();
        double init_ms = 0.0;
        double warmup_ms = 0.0;
        if (adaptive && (!is_holos || !prepared_backend || stress))
            throw holos::RuntimeError("adaptive_requires_holos_without_builtin_stress");
        if (flashsr && (!is_holos || !prepared_backend || stress))
            throw holos::RuntimeError("flashsr_requires_holos_without_builtin_stress");
        if (model=="supertonic-3") {
            if (backend!="cpu") throw holos::RuntimeError("unsupported_supertonic_backend");
            auto voice=env("HOLOS_SUPERTONIC_VOICE","F1");
            engine=holos::open_supertonic(asset,lib,thread_count,voice);
            init_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - init_started_at).count();
            if (warmup || probe) {
                const auto w0 = std::chrono::steady_clock::now();
                size_t samples=0;
                bool has_wave=false;
                holos::PcmSink sink([]{return false;},[&](auto pcm){
                    samples+=pcm.size();
                    for (auto v:pcm) if (v>10 || v< -10) has_wave=true;
                    return true;
                });
                if (engine->synthesize("Привіт!",1.f,sink)!=holos::EngineResult::completed || !has_wave)
                    throw holos::RuntimeError("synthesis_probe_failed");
                warmup_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - w0).count();
                if (probe) {
                    std::cout<<"{\"backend\":\"supertonic-3-ort-cpu\",\"sample_rate\":44100,\"samples\":"<<samples<<"}\n";
                    return 0;
                }
            }
            if (jobs) offline=holos::open_supertonic(asset,lib,1,voice);
        } else if (is_holos) {
            if (holos_int8 && backend!="cpu") throw holos::RuntimeError("holos_int8_requires_cpu_backend");
            auto remote_runtime=[&](unsigned window_batch) {
                auto remote=std::make_unique<holos::TritonRuntime>(triton_url,gpu,decoder_batch,window_batch);
                remote->ready();
                return remote;
            };
            std::unique_ptr<holos::Runtime> runtime;
            if (backend=="cpu") runtime=holos::open_ort_cpu(asset,lib,thread_count,holos_int8);
            else if (backend=="triton" || gpu) runtime=remote_runtime(1);
            else throw holos::RuntimeError("invalid_backend");
            const auto live_model=std::make_shared<holos::SpeechModel>(asset,std::move(runtime),backend!="cpu",stress,adaptive,all_voices,holos_int8);
            const auto holos_engine=std::make_shared<HolosEngine>(live_model,holos::HolosPreset::speaker84,live_backend,stress,nullptr,all_voices,holos_int8);
            init_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - init_started_at).count();
            // Do not claim readiness before synthetic PCM has traversed each configured preset (unless --no-warmup).
            if (warmup || probe) {
                const auto w0 = std::chrono::steady_clock::now();
                holos_engine->probe(probe);
                warmup_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - w0).count();
            }
            std::vector<holos::HolosPreset> alternates;
            if (all_voices) {
                for (auto preset:holos::holos_presets())
                    if (preset!=holos::HolosPreset::speaker84) alternates.push_back(preset);
            } else if (adaptive) alternates.push_back(holos::HolosPreset::speaker43);
            auto add_voices=[&](const auto& engine_model,auto& catalog,std::string_view worker,
                               const std::shared_ptr<holos::FlashSr>& processor={}) {
                for (auto preset:alternates) {
                    auto voice=std::make_shared<HolosEngine>(engine_model,preset,worker,false,processor,all_voices,holos_int8);
                    if ((warmup || probe) && preset==holos::HolosPreset::speaker43) voice->probe(false);
                    catalog.push_back(std::move(voice));
                }
            };
            add_voices(live_model,catalog.live,live_backend);
            auto register_supertonic=[&](auto& voices,unsigned threads) {
                if (supertonic_assets.empty()) return;
                auto presets=holos::open_supertonic_presets(supertonic_assets,lib,threads);
                voices.insert(voices.end(),presets.begin(),presets.end());
            };
            register_supertonic(catalog.live,thread_count);
            std::shared_ptr<holos::FlashSr> live_flash_processor, offline_flash_processor;
            auto make_flash=[&](const std::shared_ptr<holos::SpeechModel>& model, auto& flash_catalog,std::string_view worker,
                                std::shared_ptr<holos::FlashSr>& processor) {
                processor=std::make_shared<holos::FlashSr>(asset,lib);
                auto up=std::make_shared<HolosEngine>(model,holos::HolosPreset::speaker84,worker,false,processor,all_voices,holos_int8);
                if (warmup || probe) up->probe(false);
                add_voices(model,flash_catalog,worker,processor);
                return up;
            };
            if (flashsr) addons.flash_live=make_flash(live_model,addons.flash_adaptive.live,live_backend,live_flash_processor);
            if(probe) return 0;
            engine=holos_engine;
            if(jobs) {
                std::unique_ptr<holos::Runtime> save_runtime;
                if (gpu) save_runtime=remote_runtime(decoder_batch);
                else save_runtime=holos::open_ort_cpu(asset,lib,1,holos_int8);
                const auto jobs_model=std::make_shared<holos::SpeechModel>(asset,std::move(save_runtime),gpu,stress,adaptive,all_voices,holos_int8);
                auto primary=std::make_shared<HolosEngine>(jobs_model,holos::HolosPreset::speaker84,save_backend,stress,nullptr,all_voices,holos_int8);
                if ((warmup || probe) && (adaptive || gpu)) primary->probe(false);
                add_voices(jobs_model,catalog.offline,save_backend);
                register_supertonic(catalog.offline,1);
                if (flashsr) addons.flash_offline=make_flash(jobs_model,addons.flash_adaptive.offline,save_backend,offline_flash_processor);
#if defined(HOLOS_OPERATOR_LOCAL_EMOTION)
                if(local_emotion) {
                    const auto limits=*emotion_resources;
                    try {
                        limits.require_before_load();
                        auto candidate=std::make_shared<holos::research::EmotionExperiment>(
                            live_model,jobs_model,local_emotion->graph,local_emotion->tokenizer,lib,
                            [limits]{return limits.still_safe();});
                        candidate->verify_local_startup();
                        addons.emotion=std::move(candidate);
                    } catch(const holos::research::BlockError& e) {
                        std::cerr<<"Emotion Pacing unavailable: "<<e.what()<<"\n";
                    } catch(...) {
                        std::cerr<<"Emotion Pacing unavailable: classifier startup failed\n";
                    }
                }
#endif
                const auto voice_assets=env("HOLOS_VOICE_ENCODER_ASSETS");
                const auto voice_store=env("HOLOS_PRIVATE_VOICE_STORE");
                if (!voice_assets.empty() || !voice_store.empty()) {
                    try {
                        if (voice_assets.empty() || voice_store.empty() || !adaptive || stress || !prepared_backend ||
                            !has_file_auth || private_lan_http || (bind!="127.0.0.1" && bind!="::1"))
                            throw holos::RuntimeError("private_voice_requires_authenticated_prepared_holos");
                        addons.voice_enrollment=std::make_shared<holos::VoiceEnrollment>(voice_store,voice_assets,lib);
                        addons.private_voice=[live_model,jobs_model,live_flash_processor,offline_flash_processor,all_voices,live_backend,save_backend](
                            const holos::PrivateVoice& voice,bool offline,bool flash) -> std::shared_ptr<holos::Engine> {
                            const auto processor=offline ? offline_flash_processor : live_flash_processor;
                            if (flash && !processor) return {};
                            return std::make_shared<HolosEngine>(offline ? jobs_model : live_model,voice,
                                                                 offline ? save_backend : live_backend,
                                                                 flash ? processor : nullptr,all_voices);
                        };
                    } catch (...) {
                        addons.voice_enrollment.reset();
                        std::cerr<<"Private voices unavailable: verify local encoder and private voice store permissions.\n";
                    }
                }
                offline=std::move(primary);
            }
        } else throw holos::RuntimeError("invalid_model");
#ifdef HOLOS_CONTEXTUAL_STRESS
        if (!contextual_manifest.empty()) {
            try {
                if (!has_file_auth || private_lan_http || (bind!="127.0.0.1" && bind!="::1") ||
                    model!="holos" || !prepared_backend || stress || !offline)
                    throw holos::RuntimeError("contextual_requires_authenticated_prepared_holos");
                addons.contextual_stress=std::make_shared<holos::ContextualStress>(contextual_manifest,lib);
            } catch (...) {
                std::cerr<<"Contextual Stress unavailable: verify loopback configuration, local terms and pinned model files.\n";
            }
        }
#endif
        if (memory_budget_bytes > 0 && holos::read_process_memory().rss_bytes > memory_budget_bytes) {
            throw holos::RuntimeError("memory_budget_exceeded");
        }
        addons.profile_id = model;
        addons.warmed = warmup;
        addons.init_ms = init_ms;
        addons.warmup_ms = warmup_ms;
        addons.memory_budget_bytes = memory_budget_bytes;
        holos::Gateway gateway(bind,listen_port,token,engine,offline,std::move(catalog),std::move(addons));
        if (private_lan_http) std::cerr<<"WARNING: private LAN HTTP sends tokens and content without encryption.\n";
        std::cout<<"Holos Reader Server "<<engine->backend()<<" listening on "<<(bind.find(':') == std::string::npos ? bind : "[" + bind + "]")<<':'<<gateway.port()<<std::endl;
        std::thread stop([&]{int sig=0;if(sigwait(&stop_signals,&sig)==0) gateway.stop();});
        try { gateway.serve(); } catch(...) {
            pthread_kill(stop.native_handle(),SIGTERM); stop.join(); throw;
        }
        pthread_kill(stop.native_handle(),SIGTERM); stop.join();
    } catch(const holos::RuntimeError& e) {
        std::cerr<<"startup failed: "<<e.what()<<'\n';
        return 2;
    } catch(...) {
        std::cerr<<"server setup failed\n";
        return 2;
    }
}
