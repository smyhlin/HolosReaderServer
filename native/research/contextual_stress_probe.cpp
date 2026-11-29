// An opt-in, non-installed, synthetic stdin/file probe. No network or inference.
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <unicode/uchar.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace {
using Json=nlohmann::json;
constexpr std::string_view profile="synthetic-stress-slot-v1", mode="reader-prepared-v1";
constexpr std::string_view projection_domain="holos-reader-prepared-stress-projection-v1";
constexpr std::string_view decisions_domain="holos-reader-prepared-stress-decisions-v1";
constexpr auto request_limit=65536u, response_limit=32768u;
struct Failure:std::runtime_error {using std::runtime_error::runtime_error;};
void require(bool ok,const char* reason) {if(!ok)throw Failure(reason);}
using Digest=std::array<unsigned char,32>;
struct Hash {
    std::unique_ptr<EVP_MD_CTX,decltype(&EVP_MD_CTX_free)> ctx{EVP_MD_CTX_new(),EVP_MD_CTX_free};
    Hash(){require(ctx!=nullptr&&EVP_DigestInit_ex(ctx.get(),EVP_sha256(),nullptr)==1,"sha_setup");}
    void put(const void* p,std::size_t n){require(EVP_DigestUpdate(ctx.get(),p,n)==1,"sha_update");}
    void raw(std::string_view s){put(s.data(),s.size());}
    void raw(const Digest& d){put(d.data(),d.size());}
    void byte(unsigned char b){put(&b,1);}
    void u32(std::uint32_t x){
        for(int n=24;n>=0;n-=8)byte(static_cast<unsigned char>(x>>n));
    }
    void field(std::string_view val){
        require(val.size()<=UINT32_MAX,"frame_too_large");u32(val.size());raw(val);
    }
    Digest finish(){
        unsigned n=0;Digest out{};
        require(EVP_DigestFinal_ex(ctx.get(),out.data(),&n)==1&&n==32,"sha_complete");
        return out;
    }
};
std::string hex(const Digest& d) {
    constexpr auto glyph="0123456789abcdef";std::string s;s.reserve(64);
    for(auto c:d){s.push_back(glyph[c>>4]);s.push_back(glyph[c&15]);}return s;
}
Digest parse_digest(std::string_view x){
    require(x.size()==64,"digest_shape");
    auto nibble=[](char i){
        if(i>='0'&&i<='9')return i-'0';
        if(i>='a'&&i<='f')return i-'a'+10;
        throw Failure("digest_shape");
    };
    Digest r{};
    for(std::size_t i=0;i<32;++i)r[i]=static_cast<unsigned char>((nibble(x[i*2])<<4)|nibble(x[i*2+1]));
    return r;
}
void shape(const Json& j,std::initializer_list<std::string_view> keys){
    require(j.is_object()&&j.size()==keys.size(),"json_shape");
    for(auto k:keys)require(j.contains(k),"json_shape");
}
std::uint32_t number(const Json& v,std::uint64_t max=INT32_MAX){
    require(v.is_number_unsigned()&&v.get<std::uint64_t>()<=max,"integer_shape");
    return v.get<std::uint32_t>();
}
const std::string& string(const Json& v){require(v.is_string(),"string_shape");return v.get_ref<const std::string&>();}
std::string small_read(std::istream& source,std::size_t limit){
    std::string b(limit+1,'\0');source.read(b.data(),static_cast<std::streamsize>(b.size()));
    auto n=static_cast<std::size_t>(source.gcount());
    require(!source.bad()&&source.eof()&&n>0&&n<=limit,"input_byte_limit");
    b.resize(n);return b;
}
Json parse(std::string_view s){
    require(!s.starts_with("\xef\xbb\xbf"),"bom_not_allowed");
    std::vector<std::set<std::string>> keys;
    return Json::parse(s,[&](int depth,Json::parse_event_t event,Json& val){
        using E=Json::parse_event_t;
        require(depth<=7,"json_depth");
        if(event==E::object_start)keys.emplace_back();
        if(event==E::key)require(!keys.empty()&&keys.back().insert(string(val)).second,"duplicate_key");
        if(event==E::object_end)keys.pop_back();
        return true;
    });
}
struct Scalar{std::uint32_t cp,start,end;};
std::vector<Scalar> scalars(std::string_view s){
    std::vector<Scalar> out;
    const auto at=[&](std::size_t i){return static_cast<unsigned char>(s[i]);};
    for(std::uint32_t i=0;i<s.size();){
        auto begin=i;
        const auto c=at(i++);
        auto cp=static_cast<std::uint32_t>(c);
        unsigned more=0;
        std::uint32_t min=0;
        if(c>=0xc2&&c<=0xdf){more=1;cp=c&0x1f;min=0x80;}
        else if(c>=0xe0&&c<=0xef){more=2;cp=c&0x0f;min=0x800;}
        else if(c>=0xf0&&c<=0xf4){more=3;cp=c&7;min=0x10000;}
        else require(c<0x80,"invalid_utf8");
        require(i+more<=s.size(),"invalid_utf8");
        for(unsigned j=0;j<more;++j){
            const auto v=at(i++);require((v&0xc0)==0x80,"invalid_utf8");cp=(cp<<6)|(v&0x3f);
        }
        require(cp>=min&&cp<=0x10ffff&&(cp<0xd800||cp>0xdfff)&&cp!=0xfffd&&
            (cp>=32||cp=='\r'||cp=='\n'||cp=='\t'),"invalid_utf8_or_control");
        out.push_back({cp,begin,i});
    }
    return out;
}
bool uk_letter(std::uint32_t c){
    if((c>=U'А'&&c<=U'Щ')||(c>=U'а'&&c<=U'щ'))return true;
    return std::u32string_view(U"ЬЮЯҐЄІЇьюяґєії").find(static_cast<char32_t>(c))!=std::u32string_view::npos;
}
bool word_char(std::uint32_t c){
    return uk_letter(c)||c==0x0300||c==0x0301||
        c==U'\''||c==U'’'||c==U'ʼ';
}
bool vowel(std::uint32_t c){
    return std::u32string_view(U"аеєиіїоуюяАЕЄИІЇОУЮЯ").find(static_cast<char32_t>(c))!=std::u32string_view::npos;
}
struct Variant {std::string base;std::size_t position;};
Variant parse_variant(std::string_view s){
    require(!s.empty()&&s.size()<=64,"variant_size");
    const auto seq=scalars(s);
    std::size_t accents=0;Scalar mark{};
    for(std::size_t i=0;i<seq.size();++i){
        const auto c=seq[i].cp;require(word_char(c)&&c!=0x0300,"variant_lexical_shape");
        if(c==0x0301){
            require(i>0&&vowel(seq[i-1].cp)&&++accents==1,"variant_acute");
            mark=seq[i];
        }
    }
    require(accents==1,"variant_acute");
    return {std::string(s.substr(0,mark.start))+std::string(s.substr(mark.end)),mark.start};
}
struct Segment{
    std::uint32_t index;
    std::string prepared;
    std::vector<Scalar> scalar;
};
struct Address {
    std::uint32_t index,start,end;
    auto key() const {return std::tie(index,start,end);}
    bool operator==(const Address&)const=default;
    void put(Hash& h)const{h.u32(index);h.u32(start);h.u32(end);}
};
Address address(const Json& j){
    return {number(j.at("segmentIndex")),number(j.at("byteStart")),number(j.at("byteEnd"))};
}
struct Slot{Address where;std::vector<std::string> allowed;std::string current;};
struct Plan {
    Digest snapshot,projection,request;
    std::vector<Segment> segments;
    std::vector<Slot> slots;
};
void profile_prefix(Hash& h,std::string_view tag){
    h.field(tag);h.u32(1);h.field(profile);h.field(mode);
}
Digest projection(const Plan& p){
    Hash h;profile_prefix(h,projection_domain);h.raw(p.snapshot);
    h.u32(p.segments.size());
    for(const auto& s:p.segments){h.u32(s.index);h.field(s.prepared);}
    h.u32(p.slots.size());
    for(const auto& sl:p.slots){sl.where.put(h);h.u32(sl.allowed.size());for(const auto& a:sl.allowed)h.field(a);}
    return h.finish();
}
Plan read_plan(std::string_view exact){
    const auto j=parse(exact);
    shape(j,{"version","profile","textMode","snapshotSha256","projectionSha256","segments","slots"});
    require(number(j.at("version"),1)==1&&j.at("profile")==profile&&j.at("textMode")==mode,"unsupported_profile");
    Plan p{};
    p.snapshot=parse_digest(string(j.at("snapshotSha256")));
    p.projection=parse_digest(string(j.at("projectionSha256")));
    Hash exact_hash;exact_hash.raw(exact);p.request=exact_hash.finish();
    const auto& segs=j.at("segments");
    require(segs.is_array()&&segs.size()<=16,"segment_count");
    for(const auto& node:segs){
        shape(node,{"segmentIndex","text"});
        const auto id=number(node.at("segmentIndex"));
        require(p.segments.empty()||p.segments.back().index<id,"segment_order");
        const auto& text=string(node.at("text"));
        require(!text.empty()&&text.size()<=4096,"segment_size");
        auto unicode=scalars(text);
        require(unicode.size()<=2000,"segment_scalar_limit");
        require(std::ranges::none_of(unicode,[](const auto& x){return u_isdigit(static_cast<UChar32>(x.cp));}),
                "not_prepared_literal_digit");
        p.segments.push_back({id,text,std::move(unicode)});
    }
    const auto& slots=j.at("slots");
    require(slots.is_array()&&slots.size()<=32,"slot_count");
    std::set<std::uint32_t> used;
    for(const auto& node:slots){
        shape(node,{"segmentIndex","byteStart","byteEnd","allowed"});
        const auto a=address(node);
        require(a.start<a.end,"invalid_slot_extent");
        if(!p.slots.empty()){
            const auto& last=p.slots.back().where;
            require(last.key()<a.key(),"slot_order_or_duplicate");
            require(last.index!=a.index||last.end<=a.start,"slot_overlap");
        }
        const auto source=std::ranges::find(p.segments,a.index,&Segment::index);
        require(source!=p.segments.end()&&a.end<=source->prepared.size(),"slot_not_in_segment");
        const auto sl_start=std::ranges::lower_bound(source->scalar,a.start,{},&Scalar::start);
        const auto sl_end=std::ranges::lower_bound(source->scalar,a.end,{},&Scalar::start);
        require(sl_start!=source->scalar.end()&&sl_start->start==a.start&&
                (sl_end==source->scalar.end()?a.end==source->prepared.size():sl_end->start==a.end),"non_utf8_boundary");
        require((sl_start==source->scalar.begin()||!word_char((sl_start-1)->cp))&&
                (sl_end==source->scalar.end()||!word_char(sl_end->cp)),"slot_not_whole_word");
        const auto current=source->prepared.substr(a.start,a.end-a.start);
        const auto original=parse_variant(current);
        const auto& list=node.at("allowed");
        require(list.is_array()&&list.size()>=2&&list.size()<=8,"variant_count");
        std::vector<std::string> allowed;
        std::set<std::size_t> locations;
        for(const auto& item:list){
            const auto& x=string(item);
            auto alt=parse_variant(x);
            require(x.size()==current.size()&&alt.base==original.base,"variant_changed_spelling");
            require(locations.insert(alt.position).second,"duplicate_variant_location");
            allowed.push_back(x);
        }
        require(std::ranges::find(allowed,current)!=allowed.end(),"current_not_in_allowlist");
        used.insert(a.index);
        p.slots.push_back({a,std::move(allowed),current});
    }
    require(used.size()==p.segments.size(),"unneeded_unlisted_segment");
    require(projection(p)==p.projection,"projection_sha_mismatch");
    return p;
}
// Each candidate gets its own detached model input. Other stresses and the
// authoritative byte addresses retain their Reader provenance.
Json target_view_receipt(const Plan& plan) {
    auto views=Json::array();
    for (const auto& slot : plan.slots) {
        const auto segment=std::ranges::find(plan.segments,slot.where.index,&Segment::index);
        const auto target=parse_variant(slot.current);
        const auto deletion=slot.where.start+target.position;
        constexpr std::string_view acute="\xcc\x81";
        require(std::string_view(segment->prepared).substr(deletion,acute.size())==acute,"target_acute_mismatch");
        auto view=segment->prepared;
        view.erase(deletion,acute.size());
        const auto end=slot.where.end-acute.size();
        require(std::string_view(view).substr(slot.where.start,end-slot.where.start)==target.base,
                "target_view_extent");
        // Model adapters may consume the detached view in memory. The research
        // CLI exposes only its hash and transient positions, never any text.
        Hash hash;
        hash.raw(view);
        views.push_back({{"segmentIndex",slot.where.index},{"byteStart",slot.where.start},
                         {"byteEnd",slot.where.end},{"viewByteEnd",end},
                         {"viewSha256",hex(hash.finish())}});
    }
    return {{"requestSha256",hex(plan.request)},{"views",std::move(views)}};
}

struct Resolution {Address where;std::optional<std::string> replacement;};
std::vector<Resolution> read_fixture(std::string_view fixture,const Plan& input){
    const auto script=parse(fixture);
    shape(script,{"profile","projectionSha256","decisions"});
    require(script.at("profile")==profile&&
            parse_digest(string(script.at("projectionSha256")))==input.projection,"fixture_projection_mismatch");
    const auto& seq=script.at("decisions");
    require(seq.is_array()&&seq.size()==input.slots.size(),"incomplete_fixture_decisions");
    std::vector<Resolution> result;
    for(std::size_t i=0;i<seq.size();++i){
        const auto& f=seq[i];shape(f,{"segmentIndex","byteStart","byteEnd","replacement"});
        const auto a=address(f);
        const auto& slot=input.slots[i];
        require(a==slot.where,"fixture_decision_order_or_duplicate");
        std::optional<std::string> replacement;
        if(!f.at("replacement").is_null()){
            const auto& x=string(f.at("replacement"));
            require(x!=slot.current&&std::ranges::find(slot.allowed,x)!=slot.allowed.end(),"replacement_not_allowed");
            replacement=x;
        }
        result.push_back({a,std::move(replacement)});
    }
    return result;
}
Json reply(const Plan& p,const std::vector<Resolution>& decision){
    Hash h;profile_prefix(h,decisions_domain);h.raw(p.snapshot);h.raw(p.projection);h.raw(p.request);
    h.u32(decision.size());
    auto list=Json::array();
    for(const auto& d:decision){
        d.where.put(h);h.byte(d.replacement?1:0);
        if(d.replacement)h.field(*d.replacement);
        list.push_back({{"segmentIndex",d.where.index},{"byteStart",d.where.start},{"byteEnd",d.where.end},
                       {"replacement",d.replacement?Json(*d.replacement):Json(nullptr)}});
    }
    return {{"version",1},{"profile",profile},{"textMode",mode},{"snapshotSha256",hex(p.snapshot)},
            {"projectionSha256",hex(p.projection)},{"requestSha256",hex(p.request)},
            {"decisionsSha256",hex(h.finish())},{"decisions",std::move(list)}};
}
}
int main(int argc,char** argv)try{
    const bool view_check=argc==2&&std::string_view(argv[1])=="--check-target-views";
    require(view_check||(argc==3&&std::string_view(argv[1])=="--synthetic-decisions"),
            "synthetic_decisions_fixture_required");
    const auto input=read_plan(small_read(std::cin,request_limit));
    if (view_check) {
        const auto output=target_view_receipt(input).dump();
        require(output.size()+1<=response_limit,"response_byte_limit");
        std::cout<<output<<'\n';
        return std::cout?0:1;
    }
    const auto path=std::filesystem::path(argv[2]);
    require(std::filesystem::is_regular_file(path)&&!std::filesystem::is_symlink(path),"not_a_regular_fixture_file");
    std::ifstream prepared(path,std::ios::binary);
    require(prepared.good(),"cannot_open_synthetic_fixture");
    const auto changes=read_fixture(small_read(prepared,response_limit),input);
    const auto output=reply(input,changes).dump();
    require(output.size()+1<=response_limit,"response_byte_limit");
    std::cout<<output<<'\n';
    return std::cout?0:1;
}catch(const Failure& e){
    std::cerr<<e.what()<<'\n';return 2;
}catch(...){
    // Fixed diagnostic: JSON errors or filesystem exceptions could include input bytes.
    std::cerr<<"invalid_synthetic_fixture\n";return 2;
}
