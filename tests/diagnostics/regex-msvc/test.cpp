#include <regex>
#include <string>
#include <vector>
#include <tuple>
#include <iostream>
using Rule = std::tuple<std::string, std::string>;
const std::vector<Rule> rules = {
    {R"(^(?:[\s.!?-]|–|—|…)+$)", ""},
    {R"(^\s*시청해\s*주셔서\s*감사합니다(?:[.!\s]|…)*$)", ""},
    {R"(^\s*다음\s*영상에서\s*만나요(?:[.!\s]|…)*$)", ""},
    {R"(^\s*\*?(music|음악)\*?\s*$)", ""},
    {R"(^\s*지금까지\s*뉴스\s*스토리였습니다(?:[.!\s]|…)*$)", ""},
    {R"(^\s*-끝-\s*$)", ""},
    {R"(^\s*(?:시청해\s*주셔서\s*감사합니다|다음\s*영상에서\s*만나요|한글\s*자막\s*by\s*한효정|(?:한글\s*)?자막\s*제공(?:\s*및\s*자막\s*제공){1,3}\s*및\s*광고를\s*포함하고\s*있습니다|지금까지\s*뉴스\s*스토리였습니다|이\s*시각\s*세계였습니다|MBC\s*뉴스\s*김성현입니다)\s*[.!?]?\s*$)", ""}
};
// Replacement loop from deployed 57374e7, transcription-filter-callbacks.cpp.
std::string apply(std::string str_copy, const std::vector<Rule>& filter_words_replace) {
    for (const auto &filter_words : filter_words_replace) {
        str_copy = std::regex_replace(str_copy,
                                      std::regex(std::get<0>(filter_words),
                                                 std::regex_constants::icase),
                                      std::get<1>(filter_words));
    }
    return str_copy;
}
int main() {
    for (std::size_t i=0;i<rules.size();++i) {
        try {
            std::regex expression(std::get<0>(rules[i]),std::regex_constants::icase);
            std::cout << "Rule " << i+1 << " compiled\n";
        } catch (const std::regex_error &e) {
            std::cerr << "Rule " << i+1 << " threw " << e.what() << '\n';
            return 1;
        }
    }
    const std::vector<std::string> positive = {
        R"( )",
        R"(...)",
        R"(!?)",
        R"(–)",
        R"(—)",
        R"(…)",
        R"( -…!?—– )",
        R"(시청해 주셔서 감사합니다)",
        R"(시청해주셔서감사합니다)",
        R"(시청해 주셔서 감사합니다…)",
        R"( 시청해 주셔서 감사합니다! )",
        R"(시청해 주셔서 감사합니다?)",
        R"(다음 영상에서 만나요)",
        R"(다음영상에서만나요…)",
        R"(다음 영상에서 만나요?)",
        R"(music)",
        R"(MUSIC)",
        R"(*Music*)",
        R"(음악)",
        R"(*음악*)",
        R"( 음악 )",
        R"(지금까지 뉴스 스토리였습니다)",
        R"(지금까지뉴스스토리였습니다…)",
        R"(지금까지 뉴스 스토리였습니다?)",
        R"(-끝-)",
        R"( -끝- )",
        R"(한글 자막 by 한효정)",
        R"(한글자막 BY 한효정!)",
        R"(자막 제공 및 자막 제공 및 광고를 포함하고 있습니다)",
        R"(한글 자막 제공 및 자막 제공 및 자막 제공 및 광고를 포함하고 있습니다.)",
        R"(자막 제공 및 자막 제공 및 자막 제공 및 자막 제공 및 광고를 포함하고 있습니다)",
        R"(이 시각 세계였습니다)",
        R"(MBC 뉴스 김성현입니다)",
        R"(mbc 뉴스 김성현입니다!)"
    };
    const std::vector<std::string> negative = {
        R"(안녕하세요)",
        R"(하나님의 은혜에 감사합니다.)",
        R"(감사합니다)",
        R"(시청해 주셔서 감사합니다. 오늘은 기도하겠습니다.)",
        R"(오늘 음악을 함께 들어요.)",
        R"(음악은 하나님의 선물입니다)",
        R"(Music is a gift.)",
        R"(music|음악)",
        R"(믿음…)",
        R"(— 주님을 찬양합니다)",
        R"(…말씀을 읽겠습니다)",
        R"(끝)",
        R"(끝까지 믿음을 지킵시다)",
        R"(다음 영상에서 만나요라는 말을 했습니다)",
        R"(뉴스 스토리였습니다)",
        R"(MBC 뉴스에서 보도했습니다)",
        R"(한글 자막이 필요합니다)",
        R"(예수 그리스도께서 우리를 사랑하십니다!)",
        R"(자막 제공 및 광고를 포함하고 있습니다)",
        R"(자막 제공 및 자막 제공 및 자막 제공 및 자막 제공 및 자막 제공 및 광고를 포함하고 있습니다)",
        R"(한효정)",
        R"(하나님, 감사합니다!)",
        R"(기도합시다.)",
        R"(오늘도 함께 예배합니다.)"
    };
    std::size_t pass=0, fail=0;
    for(const auto& p:positive) {
        if(apply(p,rules).empty()) ++pass;
        else {++fail; std::cerr<<"Expected suppressed: "<<p<<'\n';}
    }
    for(const auto& n:negative) {
        if(apply(n,rules)==n) ++pass;
        else {++fail; std::cerr<<"Unexpected change: "<<n<<'\n';}
    }
    std::cout<<"Sequential replacements: "<<pass<<" passed, "<<fail<<" failed\n";
    try {
        std::regex bad(R"((?i)^\s*\*?(music\|음악)\*?\s*$)",std::regex_constants::icase);
        std::cerr<<"Original unexpectedly compiled\n"; ++fail;
    } catch (const std::regex_error& e) {
        std::cout<<"Original fails as expected: "<<e.what()<<'\n';
    }
    return fail?1:0;
}
