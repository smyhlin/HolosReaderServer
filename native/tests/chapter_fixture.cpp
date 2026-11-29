#include "../src/chapter.hpp"
#include <vector>

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    holos::ChapterWriter chapter(argv[1]);
    chapter.begin(2);
    chapter.append(std::vector<int16_t>(24000, -259));
    chapter.finish_block();
    chapter.begin(7);
    chapter.append(std::vector<int16_t>(12000, 516));
    chapter.finish_block();
    chapter.publish();
}
