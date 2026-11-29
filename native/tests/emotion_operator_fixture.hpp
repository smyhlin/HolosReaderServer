#pragma once
#include "emotion_http.hpp"

#ifndef HOLOS_EMOTION_TEST_FIXTURE
#error The synthetic classifier cannot be compiled into an ordinary or operator executable
#endif

namespace holos::research {
struct SyntheticEmotionFixture {
    class Classifier final:public PacingClassifier {
    public:
        bool heuristic() const noexcept override { return true; }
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
            // Adapt the existing policy table without making an emotion
            // prediction. The selectors mean faster, slower, and ordinary.
            while (text.ends_with("»") || text.ends_with("”") || text.ends_with("\""))
                text.remove_suffix(text.ends_with("\"") ? 1 : text.ends_with("»") ? 2 : 3);
            const int label = text.ends_with("!") ? 0 :
                              (text.ends_with("…") || text.ends_with("...")) ? 3 : 6;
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
