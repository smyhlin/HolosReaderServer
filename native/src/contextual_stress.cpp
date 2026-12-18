// Projection validation is shared in origin with the protected-span research checkpoint.
#include "holos/contextual_stress.hpp"
#include "ort_api.hpp"

#define ORT_API_MANUAL_INIT
#include <onnxruntime_cxx_api.h>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <unicode/uchar.h>
#include <unicode/unistr.h>
#include <chrono>
#include <cmath>
#include <limits>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace holos {
namespace {
using Json=nlohmann::json;
constexpr std::string_view profile=contextual_profile, mode="reader-prepared-v1";
constexpr std::string_view projection_domain="holos-reader-prepared-stress-projection-v1";
constexpr std::string_view decisions_domain="holos-reader-prepared-stress-decisions-v1";
constexpr auto response_limit=32768u;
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
struct Resolution {Address where;std::optional<std::string> replacement;};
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

namespace {
constexpr std::string_view graph_hash = "d7a803503e7db3964872f1b3acf9297318a149e05c708ce7f248ab62b077b80c";
constexpr std::string_view tokenizer_hash = "f0613bf3cc01f740ef6d0da6c4dea3ab3fd5a1fd64a202c1b4d79c21e5333332";

std::filesystem::path local_file(std::string_view value) {
    std::filesystem::path path(value);
    require(path.is_absolute() && std::filesystem::canonical(path) == path &&
        std::filesystem::is_regular_file(path), "contextual_local_file_required");
    return path;
}

void verify_asset_file(const std::filesystem::path& path, std::uintmax_t size, std::string_view expected) {
    require(std::filesystem::file_size(path) == size, "contextual_asset_size");
    std::ifstream input(path, std::ios::binary);
    require(input.good(), "contextual_asset_open");
    Hash hash;
    std::array<char, 16 * 1024> buffer{};
    while (input) {
        input.read(buffer.data(), buffer.size());
        hash.put(buffer.data(), static_cast<std::size_t>(input.gcount()));
    }
    require(input.eof() && !input.bad() && hex(hash.finish()) == expected, "contextual_asset_digest");
}

std::u16string utf16(std::string_view text) {
    const auto converted = icu::UnicodeString::fromUTF8(icu::StringPiece(text.data(), static_cast<int32_t>(text.size())));
    return std::u16string(converted.getBuffer(), static_cast<std::size_t>(converted.length()));
}

bool whitespace(char16_t c) { return u_isWhitespace(c) || u_isJavaSpaceChar(c); }

class StressTokenizer {
public:
    struct Span { std::int64_t id; std::size_t start, end; };
    explicit StressTokenizer(const std::filesystem::path& path) {
        std::ifstream input(path, std::ios::binary);
        const auto data = Json::parse(small_read(input, 3 * 1024 * 1024));
        const auto& vocabulary = data.at("model").at("vocab");
        require(vocabulary.is_array() && !vocabulary.empty() && vocabulary.size() <= 500000, "contextual_vocabulary");
        table.reserve(vocabulary.size());
        for (std::size_t i = 0; i < vocabulary.size(); ++i) {
            const auto& entry = vocabulary.at(i);
            auto word = utf16(string(entry.at(0)));
            const auto score = entry.at(1).get<double>();
            require(!word.empty() && word.size() <= 512 && std::isfinite(score), "contextual_vocabulary_piece");
            longest = std::max(longest, word.size());
            table.insert_or_assign(std::move(word), Piece{static_cast<std::int64_t>(i), score});
        }
        for (const auto& token : data.at("added_tokens")) {
            const auto name = string(token.at("content"));
            if (name == "<s>") bos = token.at("id").get<std::int64_t>();
            if (name == "</s>") eos = token.at("id").get<std::int64_t>();
            if (name == "<unk>") unk = token.at("id").get<std::int64_t>();
        }
    }

    std::vector<Span> encode(std::u16string_view text) const {
        const auto first = std::ranges::find_if_not(text, whitespace);
        const auto last = std::find_if_not(text.rbegin(), text.rend(), whitespace).base();
        if (first >= last) return {};
        std::u16string normalized;
        std::vector<std::size_t> offsets;
        bool space = true;
        for (auto it = first; it != last; ++it) {
            const bool ws = whitespace(*it);
            const auto offset = static_cast<std::size_t>(it - text.begin());
            if ((ws && !space) || (!ws && normalized.empty())) {
                normalized.push_back(u'▁');
                offsets.push_back(offset);
            }
            if (!ws) {
                normalized.push_back(*it);
                offsets.push_back(offset);
            }
            space = ws;
        }
        struct Path { double score; std::size_t length; std::int64_t id; };
        std::vector<Path> best(normalized.size() + 1, {-std::numeric_limits<double>::infinity(), 1, unk});
        best.front().score = 0;
        for (std::size_t i = 0; i < normalized.size(); ++i) {
            if (!std::isfinite(best[i].score)) continue;
            bool matched = false;
            for (std::size_t end = i + 1; end <= std::min(normalized.size(), i + longest); ++end) {
                const auto entry = table.find(normalized.substr(i, end - i));
                if (entry == table.end()) continue;
                matched = true;
                const auto score = best[i].score + entry->second.score;
                if (score > best[end].score) best[end] = {score, end - i, entry->second.id};
            }
            if (!matched && best[i].score - 25 > best[i + 1].score) best[i + 1] = {best[i].score - 25, 1, unk};
        }
        std::vector<Span> spans;
        for (auto end = normalized.size(); end > 0;) {
            const auto start = end - best[end].length;
            spans.push_back({best[end].id, offsets[start], offsets[end - 1] + 1});
            end = start;
        }
        std::ranges::reverse(spans);
        if (spans.size() > 510) spans.resize(510);
        return spans;
    }

    std::int64_t bos = 0, eos = 2;
private:
    struct Piece { std::int64_t id; double score; };
    std::int64_t unk = 3;
    std::unordered_map<std::u16string, Piece> table;
    std::size_t longest = 1;
};

std::size_t vowel_ordinal(std::string_view word) {
    std::size_t count = 0;
    for (const auto c : scalars(word)) {
        if (c.cp == 0x0301) return count - 1;
        if (vowel(c.cp)) ++count;
    }
    throw Failure("contextual_invalid_variant");
}
}

struct ContextualStress::State {
    StressTokenizer tokenizer;
    Ort::Env env{ORT_LOGGING_LEVEL_FATAL, "holos-contextual-stress"};
    Ort::Session model{nullptr};
    std::mutex mutex;
    std::string recipe_id;

    State(const std::filesystem::path& graph, const std::filesystem::path& tokenizer_path) : tokenizer(tokenizer_path) {
        env.DisableTelemetryEvents();
        Ort::SessionOptions options;
        const unsigned hw = std::thread::hardware_concurrency();
        const int intra_threads = static_cast<int>(std::clamp(hw > 1 ? hw / 2 : 1u, 1u, 4u));
        options.SetIntraOpNumThreads(intra_threads);
        options.SetInterOpNumThreads(1);
        options.AddConfigEntry("session.intra_op.allow_spinning", "0");
        model = Ort::Session(env, graph.c_str(), options);
        require(model.GetInputCount() == 3 && model.GetOutputCount() == 1, "contextual_graph_shape");
        Hash digest;
        digest.field(contextual_profile);
        digest.field(graph_hash);
        digest.field(tokenizer_hash);
        recipe_id = hex(digest.finish());
    }

    std::optional<std::string> predict(const Segment& segment, const Slot& slot, Ort::RunOptions& run) {
        auto detached = segment.prepared;
        const auto variant = parse_variant(slot.current);
        detached.erase(slot.where.start + variant.position, 2);
        const auto text = utf16(detached);
        const auto start = utf16(std::string_view(detached).substr(0, slot.where.start)).size();
        const auto end = start + utf16(variant.base).size();
        const auto window_start = start > 280 ? start - 280 : 0;
        const auto window_end = std::min(end + 280, text.size());
        const auto spans = tokenizer.encode(std::u16string_view(text).substr(window_start, window_end - window_start));
        const auto relative_start = start - window_start;
        const auto relative_end = end - window_start;
        const auto overlaps = [&](const auto& span) { return span.end > relative_start && span.start < relative_end; };
        const auto first = std::ranges::find_if(spans, overlaps);
        if (first == spans.end()) return std::nullopt;
        const auto last = std::find_if(spans.rbegin(), spans.rend(), overlaps).base();
        const auto target_start = static_cast<std::size_t>(first - spans.begin());
        const auto target_end = static_cast<std::size_t>(last - spans.begin());
        constexpr std::size_t max_body = 158;
        if (target_end - target_start > max_body) return std::nullopt;
        const auto center = (target_start + target_end - 1) / 2;
        const auto from = spans.size() <= max_body ? 0 :
            std::min(center > max_body / 2 ? center - max_body / 2 : 0, spans.size() - max_body);
        const auto to = std::min(spans.size(), from + max_body);
        if (target_start < from || target_end > to) return std::nullopt;

        std::vector<std::int64_t> ids{tokenizer.bos};
        std::vector<float> word{0};
        for (auto i = from; i < to; ++i) {
            ids.push_back(spans[i].id);
            word.push_back(i >= target_start && i < target_end ? 1.0f : 0.0f);
        }
        ids.push_back(tokenizer.eos);
        word.push_back(0);
        std::vector<std::int64_t> attention(ids.size(), 1);
        auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        const std::int64_t shape[] = {1, static_cast<std::int64_t>(ids.size())};
        std::array<Ort::Value,3> input = {
            Ort::Value::CreateTensor<std::int64_t>(memory, ids.data(), ids.size(), shape, 2),
            Ort::Value::CreateTensor<std::int64_t>(memory, attention.data(), attention.size(), shape, 2),
            Ort::Value::CreateTensor<float>(memory, word.data(), word.size(), shape, 2)
        };
        constexpr const char* in_names[] = {"input_ids", "attention_mask", "word_mask"};
        constexpr const char* out_names[] = {"logits"};
        auto output = model.Run(run, in_names, input.data(), input.size(), out_names, 1);
        const auto info = output[0].GetTensorTypeAndShapeInfo();
        require(info.GetElementType() == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT &&
            info.GetShape() == std::vector<std::int64_t>{1,8}, "contextual_output_shape");
        const auto* logits = output[0].GetTensorData<float>();
        require(std::all_of(logits, logits + 8, [](float value) { return std::isfinite(value); }), "contextual_output_values");
        const std::string* selected = nullptr;
        auto score = -std::numeric_limits<float>::infinity();
        for (const auto& candidate : slot.allowed) {
            const auto index = vowel_ordinal(candidate);
            if (index < 8 && logits[index] > score) {
                selected = &candidate;
                score = logits[index];
            }
        }
        return selected && *selected != slot.current ? std::optional<std::string>(*selected) : std::nullopt;
    }
};

ContextualStress::ContextualStress(const std::filesystem::path& manifest, const std::filesystem::path& ort) {
    std::ifstream input(local_file(manifest.string()), std::ios::binary);
    const auto config = parse(small_read(input, 8192));
    shape(config, {"graph", "tokenizer", "terms", "operatorReviewedExactTermsForLocalUse"});
    require(config.at("operatorReviewedExactTermsForLocalUse") == true, "contextual_terms_review_required");
    const auto graph = local_file(string(config.at("graph")));
    const auto tokenizer = local_file(string(config.at("tokenizer")));
    const auto terms = local_file(string(config.at("terms")));
    require(std::filesystem::file_size(terms) > 0 && std::filesystem::file_size(terms) <= 1024 * 1024, "contextual_terms_file");
    verify_asset_file(graph, 440469851, graph_hash);
    verify_asset_file(tokenizer, 2367360, tokenizer_hash);
    bind_api(ort);
    state_ = std::make_unique<State>(graph, tokenizer);
}

ContextualStress::~ContextualStress() = default;
std::string_view ContextualStress::recipe() const noexcept { return state_->recipe_id; }

std::string ContextualStress::resolve(std::string_view request, const std::function<bool()>& cancelled) {
    Plan plan;
    try {
        plan = read_plan(request);
    } catch (...) {
        throw ContextualPayload("contextual_invalid_projection");
    }
    std::unique_lock lock(state_->mutex, std::try_to_lock);
    if (!lock) throw ContextualBusy("contextual_busy");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    const auto stop = [&] { return cancelled() || std::chrono::steady_clock::now() >= deadline; };
    Ort::RunOptions run;
    std::jthread monitor([&](std::stop_token quit) {
        while (!quit.stop_requested()) {
            if (stop()) {
                try { run.SetTerminate(); } catch (...) {}
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    std::vector<Resolution> decisions;
    for (const auto& slot : plan.slots) {
        if (stop()) throw ContextualBusy("contextual_timeout");
        const auto segment = std::ranges::find(plan.segments, slot.where.index, &Segment::index);
        try {
            decisions.push_back({slot.where, state_->predict(*segment, slot, run)});
        } catch (...) {
            if (stop()) throw ContextualBusy("contextual_timeout");
            throw;
        }
    }
    if (stop()) throw ContextualBusy("contextual_timeout");
    auto result = reply(plan, decisions).dump();
    require(result.size() <= response_limit, "contextual_response_limit");
    return result;
}
}
