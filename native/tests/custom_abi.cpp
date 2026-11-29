// Local mock backend ABI. Does not load or emulate NVIDIA Triton's scheduler.
#include <triton/core/tritonbackend.h>
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

struct TRITONSERVER_Error { TRITONSERVER_Error_Code code; };
struct TRITONBACKEND_Model { std::string repository; };
struct TRITONBACKEND_ModelInstance { TRITONBACKEND_Model model; void* state = nullptr; };
struct TRITONBACKEND_Input { std::vector<unsigned char> raw; };
struct TRITONBACKEND_Request {
    TRITONBACKEND_Input input;
    unsigned chunks=0, final=0, released=0, cancelled_after=0, errors=0;
    bool wave=false;
};
struct TRITONBACKEND_ResponseFactory { TRITONBACKEND_Request* request; };
struct TRITONBACKEND_Output { std::vector<unsigned char> raw; std::string name; };
struct TRITONBACKEND_Response { TRITONBACKEND_Request* request; std::vector<TRITONBACKEND_Output> outs; };

using E=TRITONSERVER_Error*;
extern "C" {
E TRITONSERVER_ErrorNew(TRITONSERVER_Error_Code code,const char*) {return new TRITONSERVER_Error{code};}
void TRITONSERVER_ErrorDelete(E error) {delete error;}
E TRITONBACKEND_ApiVersion(uint32_t* a,uint32_t* b) {
    *a=TRITONBACKEND_API_VERSION_MAJOR;*b=TRITONBACKEND_API_VERSION_MINOR;return nullptr;
}
E TRITONBACKEND_ModelInstanceModel(TRITONBACKEND_ModelInstance* in,TRITONBACKEND_Model** out) {*out=&in->model;return nullptr;}
E TRITONBACKEND_ModelRepository(TRITONBACKEND_Model* model,TRITONBACKEND_ArtifactType* t,const char** p) {
    *t=TRITONBACKEND_ARTIFACT_FILESYSTEM; *p=model->repository.c_str(); return nullptr;
}
E TRITONBACKEND_ModelVersion(TRITONBACKEND_Model*,uint64_t* v) {*v=1;return nullptr;}
E TRITONBACKEND_ModelInstanceKind(TRITONBACKEND_ModelInstance*,TRITONSERVER_InstanceGroupKind* t) {*t=TRITONSERVER_INSTANCEGROUPKIND_CPU;return nullptr;}
E TRITONBACKEND_ModelInstanceDeviceId(TRITONBACKEND_ModelInstance*,int32_t* id) {*id=0;return nullptr;}
E TRITONBACKEND_ModelInstanceSetState(TRITONBACKEND_ModelInstance* in,void* ptr) {in->state=ptr;return nullptr;}
E TRITONBACKEND_ModelInstanceState(TRITONBACKEND_ModelInstance* in,void** ptr) {*ptr=in->state;return nullptr;}
E TRITONBACKEND_RequestInputCount(TRITONBACKEND_Request*,uint32_t* n) {*n=1;return nullptr;}
E TRITONBACKEND_RequestInputByIndex(TRITONBACKEND_Request* r,uint32_t,TRITONBACKEND_Input** p) {*p=&r->input;return nullptr;}
E TRITONBACKEND_InputProperties(TRITONBACKEND_Input* in,const char** name,TRITONSERVER_DataType* type,
                               const int64_t** shape,uint32_t* dims,uint64_t* size,uint32_t* buffers) {
    static const int64_t one=1;
    *name="text";*type=TRITONSERVER_TYPE_BYTES;*shape=&one;*dims=1;*size=in->raw.size();*buffers=1;return nullptr;
}
E TRITONBACKEND_InputBuffer(TRITONBACKEND_Input* in,uint32_t,const void** out,
                           uint64_t* size,TRITONSERVER_MemoryType* mem,int64_t*) {
    *out=in->raw.data();*size=in->raw.size();*mem=TRITONSERVER_MEMORY_CPU;return nullptr;
}
E TRITONBACKEND_RequestOutputCount(TRITONBACKEND_Request*,uint32_t* n) {*n=0;return nullptr;}
E TRITONBACKEND_RequestOutputName(TRITONBACKEND_Request*,uint32_t,const char**) {return TRITONSERVER_ErrorNew(TRITONSERVER_ERROR_INTERNAL,"unexpected");}
E TRITONBACKEND_RequestIsCancelled(TRITONBACKEND_Request* r,bool* value) {
    *value=r->cancelled_after && r->chunks>=r->cancelled_after;
    return nullptr;
}
E TRITONBACKEND_RequestRelease(TRITONBACKEND_Request* r,uint32_t flag) {
    if(flag!=TRITONSERVER_REQUEST_RELEASE_ALL) return TRITONSERVER_ErrorNew(TRITONSERVER_ERROR_INTERNAL,"release");
    ++r->released;return nullptr;
}
E TRITONBACKEND_ResponseFactoryNew(TRITONBACKEND_ResponseFactory** out,TRITONBACKEND_Request* r) {*out=new TRITONBACKEND_ResponseFactory{r};return nullptr;}
E TRITONBACKEND_ResponseFactoryDelete(TRITONBACKEND_ResponseFactory* f) {delete f;return nullptr;}
E TRITONBACKEND_ResponseFactorySendFlags(TRITONBACKEND_ResponseFactory* f,uint32_t flags) {
    if(flags==TRITONSERVER_RESPONSE_COMPLETE_FINAL) ++f->request->final;
    return nullptr;
}
E TRITONBACKEND_ResponseNew(TRITONBACKEND_Response** p,TRITONBACKEND_Request* r) {*p=new TRITONBACKEND_Response{r,{}};return nullptr;}
E TRITONBACKEND_ResponseNewFromFactory(TRITONBACKEND_Response** p,TRITONBACKEND_ResponseFactory* f) {return TRITONBACKEND_ResponseNew(p,f->request);}
E TRITONBACKEND_ResponseDelete(TRITONBACKEND_Response* r) {delete r;return nullptr;}
E TRITONBACKEND_ResponseOutput(TRITONBACKEND_Response* res,TRITONBACKEND_Output** out,
                               const char* name,TRITONSERVER_DataType,const int64_t*,uint32_t) {
    res->outs.push_back({{},name});*out=&res->outs.back();return nullptr;
}
E TRITONBACKEND_OutputBuffer(TRITONBACKEND_Output* out,void** p,uint64_t n,TRITONSERVER_MemoryType* mem,int64_t*) {
    out->raw.resize(n);*p=out->raw.data();*mem=TRITONSERVER_MEMORY_CPU;return nullptr;
}
E TRITONBACKEND_ResponseSend(TRITONBACKEND_Response* p,uint32_t flags,E error) {
    auto& r=*p->request;
    if(flags==TRITONSERVER_RESPONSE_COMPLETE_FINAL) ++r.final;
    if(error) ++r.errors;
    else if(!p->outs.empty()) {
        ++r.chunks;
        for(const auto& out:p->outs) {
            if(out.name=="audio") r.wave|=std::ranges::any_of(out.raw,[](auto v){return v!=0;});
            if(out.name=="sample_rate" && out.raw!=std::vector<unsigned char>{0xc0,0x5d,0,0}) ++r.errors;
        }
    }
    delete p;return nullptr;
}
}
void check(E e) {
    if(e) {TRITONSERVER_ErrorDelete(e);throw std::runtime_error("unexpected mock ABI failure");}
}
TRITONBACKEND_Request request(std::string text,bool malformed=false,unsigned cancel=0) {
    TRITONBACKEND_Request r;
    const auto len=text.size()+(malformed?1:0);
    for(unsigned i=0;i<4;++i) r.input.raw.push_back(static_cast<unsigned char>(len>>(8*i)));
    r.input.raw.insert(r.input.raw.end(),text.begin(),text.end());
    r.cancelled_after=cancel;
    return r;
}
int main(int argc,char** argv) {
    if(argc!=3) {std::cerr<<"usage: holos_custom_abi model_directory cpu_runtime_so\n";return 2;}
    try {
        setenv("HOLOS_CUSTOM_ORT_LIBRARY",argv[2],1);
        check(TRITONBACKEND_Initialize(nullptr));
        TRITONBACKEND_ModelInstance inst{{argv[1]}};
        check(TRITONBACKEND_ModelInstanceInitialize(&inst));
        auto run=[&](TRITONBACKEND_Request& r) {
            auto* p=&r;
            check(TRITONBACKEND_ModelInstanceExecute(&inst,&p,1));
            if(r.final!=1||r.released!=1) throw std::runtime_error("request not finalized/released exactly once");
        };
        auto normal=request("Приві́т! Це переві́рка украї́нського озву́чення.");
        run(normal);
        if(normal.chunks<2||normal.errors||!normal.wave)throw std::runtime_error("expected streamed PCM");
        auto cancelled=request("Приві́т! Це переві́рка украї́нського озву́чення.",false,1);
        run(cancelled);
        if(cancelled.chunks!=1||cancelled.errors)throw std::runtime_error("cancellation did not stop later output");
        auto malformed=request("Приві́т!",true);
        run(malformed);
        if(malformed.chunks!=0||malformed.errors!=1)throw std::runtime_error("malformed request accepted");
        check(TRITONBACKEND_ModelInstanceFinalize(&inst));
        std::cout<<"Mock Triton ABI: real ORT PCM, cancellation, malformed input, one FINAL, one release\n";
    } catch(const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
