#pragma once
#include "emotion_http.hpp"

#ifndef HOLOS_EMOTION_TEST_FIXTURE
#error The synthetic classifier cannot be compiled into an ordinary or operator executable
#endif

namespace holos::research {
struct SyntheticEmotionFixture {
    class Classifier final:public PacingClassifier {
        static bool has(std::string_view hay,std::string_view needle) {return hay.find(needle)!=hay.npos;}
    public:
        std::vector<std::int64_t> tokens(std::string_view text) const override {
            if(text.empty()||text.size()>emotion_text_cap)throw BlockError("test_fixture_text_size");
            std::size_t words=1;
            for(char x:text) if(x==' ' || x=='\n' || x=='\t') ++words;
            if(words+2>emotion_token_cap)throw BlockError("token_cap_with_specials");
            std::vector<std::int64_t> result(words+2,3);
            result.front()=0;result.back()=2;return result;
        }
        Logits run(std::string_view text,Access,Clock::time_point end,const Stop& stop) override {
            (void)tokens(text);
            if(stop())throw BlockError("emotion_cancelled");
            if(Clock::now()>=end)throw BlockError("emotion_deadline");
            Logits result;
            result.fill(-6);
            const int label=(has(text,"раді")||has(text,"ра́ді")||has(text,"ра́дий")||has(text,"Раді")) ? 0 :
                            (has(text,"страш")||has(text,"стра́ш")) ? 1 :
                            (has(text,"печал")||has(text,"сумува")) ? 3 : 6;
            result[label]=6;
            return result;
        }
    };
    static std::shared_ptr<EmotionExperiment> create(std::shared_ptr<SpeechModel> play,
                                                     std::shared_ptr<SpeechModel> offline) {
        std::shared_ptr<EmotionExperiment> fixture(new EmotionExperiment(
            std::move(play),std::move(offline),std::make_unique<Classifier>(),[]{return true;}));
        fixture->verify_local_startup();
        return fixture;
    }
};
}
