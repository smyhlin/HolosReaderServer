// Opt-in native decoupled Triton backend. No Python or audio tempfile.
#include "holos/ort_cpu.hpp"
#include "holos/speech.hpp"
#include <triton/core/tritonbackend.h>
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace {
using Code = TRITONSERVER_Error_Code;
using E = TRITONSERVER_Error*;
constexpr auto final_flag = TRITONSERVER_RESPONSE_COMPLETE_FINAL;
constexpr std::size_t max_utf8=8'000, max_scalars=2'000, max_samples=24'000*120;
constexpr std::int32_t sample_rate=24'000;

E error(Code code, const char* msg) {return TRITONSERVER_ErrorNew(code,msg);}
void require(E e) {
    if(e) {TRITONSERVER_ErrorDelete(e); throw holos::RuntimeError("triton_backend_api_failure");}
}
void dispose(E e) noexcept {if(e) TRITONSERVER_ErrorDelete(e);}
class Reply {
    TRITONBACKEND_Request* request_;
    TRITONBACKEND_ResponseFactory* factory_=nullptr;
    bool ended_=false;
public:
    explicit Reply(TRITONBACKEND_Request* r):request_(r) {
        dispose(TRITONBACKEND_ResponseFactoryNew(&factory_,r));
    }
    ~Reply() {
        finish(TRITONSERVER_ERROR_INTERNAL,"internal_error");
        if(factory_) dispose(TRITONBACKEND_ResponseFactoryDelete(factory_));
        dispose(TRITONBACKEND_RequestRelease(request_, TRITONSERVER_REQUEST_RELEASE_ALL));
    }
    bool cancelled() const noexcept {
        bool cancelled=false;
        const auto result=TRITONBACKEND_RequestIsCancelled(request_,&cancelled);
        if(result) {dispose(result);return true;}
        return cancelled;
    }
    void finish(Code code=TRITONSERVER_ERROR_UNKNOWN,const char* msg=nullptr) noexcept {
        if(ended_) return;
        ended_=true;
        if(factory_ && (!msg || cancelled())) {
            dispose(TRITONBACKEND_ResponseFactorySendFlags(factory_,final_flag));
            return;
        }
        TRITONBACKEND_Response* res=nullptr;
        auto operation=factory_ ? TRITONBACKEND_ResponseNewFromFactory(&res,factory_)
                                : TRITONBACKEND_ResponseNew(&res,request_);
        if(operation) {dispose(operation);if(factory_) dispose(TRITONBACKEND_ResponseFactorySendFlags(factory_,final_flag));return;}
        const auto problem=error(code,msg?msg:"response_factory_failed");
        dispose(TRITONBACKEND_ResponseSend(res,final_flag,problem));
        dispose(problem);
    }
    bool audio(std::span<const std::int16_t> pcm, bool wants_pcm,bool wants_sample_rate) {
        if(!factory_ || cancelled()) return false;
        TRITONBACKEND_Response* raw=nullptr;
        require(TRITONBACKEND_ResponseNewFromFactory(&raw,factory_));
        std::unique_ptr<TRITONBACKEND_Response,void(*)(TRITONBACKEND_Response*)> res(
            raw,[](auto* p){dispose(TRITONBACKEND_ResponseDelete(p));});
        if(wants_pcm) write_output(res.get(),"audio",TRITONSERVER_TYPE_INT16,pcm.data(),pcm.size(),pcm.size_bytes());
        if(wants_sample_rate) write_output(res.get(),"sample_rate",TRITONSERVER_TYPE_INT32,
                                           &sample_rate,1,sizeof(sample_rate));
        require(TRITONBACKEND_ResponseSend(res.release(),0,nullptr));
        return true;
    }
private:
    static void write_output(TRITONBACKEND_Response* res,const char* name,
                             TRITONSERVER_DataType kind,const void* ptr,std::int64_t items,
                             std::size_t bytes) {
        TRITONBACKEND_Output* out=nullptr;
        require(TRITONBACKEND_ResponseOutput(res,&out,name,kind,&items,1));
        void* to=nullptr;
        auto mem=TRITONSERVER_MEMORY_CPU;
        std::int64_t device=0;
        require(TRITONBACKEND_OutputBuffer(out,&to,bytes,&mem,&device));
        if(!to || (mem!=TRITONSERVER_MEMORY_CPU && mem!=TRITONSERVER_MEMORY_CPU_PINNED))
            throw holos::RuntimeError("non_host_response_buffer");
        std::memcpy(to,ptr,bytes);
    }
};
std::vector<unsigned char> input_bytes(TRITONBACKEND_Input* in,std::uint32_t count,std::size_t size) {
    std::vector<unsigned char> out;
    out.reserve(size);
    if(count==0||count>32) throw holos::RuntimeError("invalid_input_chunks");
    for(std::uint32_t i=0;i<count;++i) {
        const void* p=nullptr;
        std::uint64_t n=0;
        auto mem=TRITONSERVER_MEMORY_CPU;
        std::int64_t device=0;
        require(TRITONBACKEND_InputBuffer(in,i,&p,&n,&mem,&device));
        if(n>size-out.size()||(n&&!p)||(mem!=TRITONSERVER_MEMORY_CPU&&mem!=TRITONSERVER_MEMORY_CPU_PINNED))
            throw holos::RuntimeError("invalid_input_buffer");
        if(n) {
            const auto* b=static_cast<const unsigned char*>(p);
            out.insert(out.end(),b,b+n);
        }
    }
    if(out.size()!=size) throw holos::RuntimeError("invalid_input_buffer");
    return out;
}
std::uint32_t le_u32(std::span<const unsigned char> bytes) noexcept {
    std::uint32_t value=0;
    for (unsigned i=0;i<4;++i) value|=std::uint32_t{bytes[i]}<<(8*i);
    return value;
}

bool valid_utf8(std::string_view s) {
    std::size_t i=0, scalars=0;
    while(i<s.size() && ++scalars<=max_scalars) {
        const auto b=static_cast<unsigned char>(s[i++]);
        if(b<0x80) {
            if((b<32 && b!='\r'&&b!='\n'&&b!='\t')||b==127) return false;
            continue;
        }
        const unsigned count=b>=0xc2&&b<=0xdf?1:b>=0xe0&&b<=0xef?2:b>=0xf0&&b<=0xf4?3:0;
        if(!count||i+count>s.size()) return false;
        std::uint32_t cp=b&(0x7f>>(count+1));
        for(unsigned j=0;j<count;++j) {
            const auto c=static_cast<unsigned char>(s[i++]);
            if((c&0xc0)!=0x80) return false;
            cp=(cp<<6)|(c&63);
        }
        if(cp<(count==1?128u:count==2?2048u:65536u)||cp>0x10ffff||
            (cp>=0xd800&&cp<=0xdfff)) return false;
    }
    return i==s.size()&&!s.empty();
}
struct Request {
    std::string text;
    float speed=1.0f;
    bool audio=false,sample_rate=false;
};
Request parse(TRITONBACKEND_Request* req) {
    Request request;
    std::uint32_t inputs=0;
    require(TRITONBACKEND_RequestInputCount(req,&inputs));
    if(inputs<1||inputs>3) throw holos::RuntimeError("invalid_inputs");
    bool has_text=false,has_speed=false,has_voice=false;
    for(std::uint32_t i=0;i<inputs;++i) {
        TRITONBACKEND_Input* in=nullptr;
        require(TRITONBACKEND_RequestInputByIndex(req,i,&in));
        const char* raw_name=nullptr;
        TRITONSERVER_DataType type=TRITONSERVER_TYPE_INVALID;
        const std::int64_t* shape=nullptr;
        std::uint32_t dims=0,buffers=0;
        std::uint64_t bytes=0;
        require(TRITONBACKEND_InputProperties(in,&raw_name,&type,&shape,&dims,&bytes,&buffers));
        if(!raw_name||dims!=1||!shape||shape[0]!=1||bytes<4||bytes>max_utf8+4)
            throw holos::RuntimeError("invalid_input_shape");
        const std::string_view name=raw_name;
        const auto data=input_bytes(in,buffers,bytes);
        if(name=="text"||name=="voice") {
            if(type!=TRITONSERVER_TYPE_BYTES||le_u32(data)!=data.size()-4)
                throw holos::RuntimeError("invalid_bytes_tensor");
            const auto value=std::string_view(reinterpret_cast<const char*>(data.data()+4),data.size()-4);
            if(name=="text"&&!has_text&&valid_utf8(value)) {request.text=value;has_text=true;}
            else if(name=="voice"&&!has_voice&&value=="holos-uk") has_voice=true;
            else throw holos::RuntimeError("invalid_input_text_or_voice");
        } else if(name=="speed"&&!has_speed&&bytes==4&&type==TRITONSERVER_TYPE_FP32) {
            request.speed=std::bit_cast<float>(le_u32(data));
            has_speed=true;
            if(!std::isfinite(request.speed)||request.speed<0.5f||request.speed>2.5f)
                throw holos::RuntimeError("invalid_speed");
        } else throw holos::RuntimeError("unexpected_input");
    }
    if(!has_text) throw holos::RuntimeError("missing_text");
    std::uint32_t outputs=0;
    require(TRITONBACKEND_RequestOutputCount(req,&outputs));
    if(outputs>2) throw holos::RuntimeError("unexpected_output");
    for(std::uint32_t i=0;i<outputs;++i) {
        const char* p=nullptr;
        require(TRITONBACKEND_RequestOutputName(req,i,&p));
        if(!p) throw holos::RuntimeError("unexpected_output");
        const std::string_view name=p;
        if(name=="audio"&&!request.audio) request.audio=true;
        else if(name=="sample_rate"&&!request.sample_rate) request.sample_rate=true;
        else throw holos::RuntimeError("unexpected_output");
    }
    if(outputs==0) request.audio=request.sample_rate=true;
    if(!request.audio) throw holos::RuntimeError("audio_output_required");
    return request;
}

struct InstanceState {
    explicit InstanceState(const std::filesystem::path& root,std::unique_ptr<holos::Runtime> runtime,bool gpu)
      :model(root,std::move(runtime),gpu,std::filesystem::exists(root/"stress.native.tsv")){}
    holos::SpeechModel model;
    std::mutex admission;
};
}

extern "C" E TRITONBACKEND_Initialize(TRITONBACKEND_Backend*) {
    std::uint32_t major=0,minor=0;
    if(auto e=TRITONBACKEND_ApiVersion(&major,&minor)) return e;
    if(major!=TRITONBACKEND_API_VERSION_MAJOR||minor<TRITONBACKEND_API_VERSION_MINOR)
        return error(TRITONSERVER_ERROR_UNSUPPORTED,"Holos custom backend ABI mismatch");
    return nullptr;
}

extern "C" E TRITONBACKEND_ModelInstanceInitialize(TRITONBACKEND_ModelInstance* instance) {
    try {
        TRITONBACKEND_Model* model=nullptr;
        require(TRITONBACKEND_ModelInstanceModel(instance,&model));
        TRITONBACKEND_ArtifactType kind;
        const char* path=nullptr;
        require(TRITONBACKEND_ModelRepository(model,&kind,&path));
        std::uint64_t version=0;
        require(TRITONBACKEND_ModelVersion(model,&version));
        if(kind!=TRITONBACKEND_ARTIFACT_FILESYSTEM||!path||version!=1)
            return error(TRITONSERVER_ERROR_INVALID_ARG,"Holos backend model repository invalid");
        const auto asset=std::filesystem::path(path)/std::to_string(version);
        TRITONSERVER_InstanceGroupKind device_kind;
        require(TRITONBACKEND_ModelInstanceKind(instance,&device_kind));
        const auto library=std::getenv("HOLOS_CUSTOM_ORT_LIBRARY");
        if(!library||!*library) return error(TRITONSERVER_ERROR_INVALID_ARG,"HOLOS_CUSTOM_ORT_LIBRARY required");
        std::unique_ptr<holos::Runtime> runtime;
        const bool gpu=device_kind==TRITONSERVER_INSTANCEGROUPKIND_GPU;
        if(gpu) {
            std::int32_t gpu_device=-1;
            require(TRITONBACKEND_ModelInstanceDeviceId(instance,&gpu_device));
            runtime=holos::open_ort_cuda(asset,library,2,gpu_device);
        } else if(device_kind==TRITONSERVER_INSTANCEGROUPKIND_CPU)
            runtime=holos::open_ort_cpu(asset,library,2);
        else return error(TRITONSERVER_ERROR_INVALID_ARG,"Holos backend device unsupported");
        auto state=std::make_unique<InstanceState>(asset,std::move(runtime),gpu);
        std::size_t count=0;
        bool wave=false;
        state->model.render("Приві́т! Це переві́рка озву́чення.",1.0f,[]{return false;},
            [&](auto pcm) {
                count+=pcm.size(); wave|=std::ranges::any_of(pcm,[](auto x){return x>10||x<-10;});
                return true;
            });
        if(!wave||count==0) return error(TRITONSERVER_ERROR_INTERNAL,"Holos synthesis probe failed");
        require(TRITONBACKEND_ModelInstanceSetState(instance,state.get()));
        state.release();
        return nullptr;
    } catch(...) {
        return error(TRITONSERVER_ERROR_INTERNAL,"Holos native backend setup failed");
    }
}
extern "C" E TRITONBACKEND_ModelInstanceFinalize(TRITONBACKEND_ModelInstance* instance) {
    void* ptr=nullptr;
    if(auto e=TRITONBACKEND_ModelInstanceState(instance,&ptr)) return e;
    delete static_cast<InstanceState*>(ptr);
    return nullptr;
}
extern "C" E TRITONBACKEND_ModelInstanceExecute(TRITONBACKEND_ModelInstance* instance,
                                               TRITONBACKEND_Request** requests,std::uint32_t count) {
    void* ptr=nullptr;
    if(auto e=TRITONBACKEND_ModelInstanceState(instance,&ptr)) return e; // ownership not acquired
    auto* state=static_cast<InstanceState*>(ptr);
    if(!state) return error(TRITONSERVER_ERROR_UNAVAILABLE,"Holos instance unavailable");
    for(std::uint32_t i=0;i<count;++i) {
        Reply reply(requests[i]);
        // This config is deliberately non-batching. Don't detach work or leave
        // dangling requests after returning to the Triton scheduler.
        std::unique_lock lock(state->admission,std::try_to_lock);
        if(count!=1||!lock.owns_lock()) {
            reply.finish(TRITONSERVER_ERROR_UNAVAILABLE,"Holos instance busy");
            continue;
        }
        if(reply.cancelled()) {reply.finish(); continue;}
        Request request;
        try {request=parse(requests[i]);}
        catch(...) {reply.finish(TRITONSERVER_ERROR_INVALID_ARG,"Invalid Holos request"); continue;}
        try {
            std::size_t total=0;
            const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(60);
            bool peer_finished=false;
            state->model.render(request.text,request.speed,
                [&]{return reply.cancelled()||std::chrono::steady_clock::now()>=deadline;},
                [&](auto samples) {
                    if(samples.size()>max_samples-total) throw holos::RuntimeError("too_much_audio");
                    if(!reply.audio(samples,request.audio,request.sample_rate)) return false;
                    total+=samples.size();
                    return true;
                });
            peer_finished=reply.cancelled();
            if(peer_finished) reply.finish();
            else if(std::chrono::steady_clock::now()>=deadline)
                reply.finish(TRITONSERVER_ERROR_UNAVAILABLE,"Holos synthesis timed out");
            else if(!total) reply.finish(TRITONSERVER_ERROR_INVALID_ARG,"No speakable Holos text");
            else reply.finish();
        } catch(...) {
            reply.finish(TRITONSERVER_ERROR_INTERNAL,"Holos synthesis failed");
        }
    }
    return nullptr;
}
