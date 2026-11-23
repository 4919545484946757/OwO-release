#include "stanza_tree.h"
#include "owo/model/stanza_backend.h"
#include <iostream>

using namespace owo::model::stanza_detail;
using namespace std::chrono_literals;

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
    constexpr std::string_view sentence = "学生已经准备好并参加";
    const auto fixture = [](std::string_view relation, std::size_t subject_head) {
        return std::to_string(subject_head) + ',' + std::string(relation) + ',' + hex("学生") + ';' +
            "6,advmod," + hex("已经") + ";6,advcl," + hex("准备") + ";3,compound," + hex("好") +
            ";6,cc," + hex("并") + ";0,root," + hex("参加");
    };
    const auto matched = tree_score(fixture("nsubj", 6), sentence);
    const auto other_relation = tree_score(fixture("discourse", 6), sentence);
    if (!matched || !other_relation || *matched <= *other_relation) {
        std::cerr << "The full tree should recognize the typed subject edge across four tokens\n";
        return 1;
    }
    if (tree_score(fixture("nsubj", 1), sentence) ||
        tree_score(fixture("nsubj", 99), sentence) ||
        tree_score(fixture("root", 0), sentence) ||
        tree_score(fixture("nsubj", 6), "学生已经准备好就参加")) {
        std::cerr << "Accepted a cycle, disconnected tree, extra root or altered spelling\n";
        return 2;
    }
    if (han_length(sentence) != 10 || han_length("ABC参加") != 0 ||
        owo::model::load_stanza_backend("relative.exe", "relative.py", "relative")) return 3;
    if (argc == 4) {
        using namespace owo::model;
        auto worker = load_stanza_backend(argv[1], argv[2], argv[3]);
        if (!worker) { std::cerr << worker.diagnostic << '\n'; return 4; }
        ModelRequest request{1, {}, "private source", {"中国大路的事", "中", "中国大陆的事"}, 500ms, "private context"};
        const auto ranked = worker.backend->rank(request, {});
        if (ranked.status != ModelStatus::success ||
            ranked.candidates != std::vector<std::string>{"中国大陆的事", "中", "中国大路的事"}) return 5;
        auto mixed = request;
        mixed.candidates.front() = "中国大路上的事";
        const auto mixed_ranked = worker.backend->rank(mixed, {});
        if (mixed_ranked.status != ModelStatus::success ||
            mixed_ranked.candidates != std::vector<std::string>{"中国大陆的事", "中", "中国大路上的事"}) return 10;
        auto blocked = request;
        blocked.candidates.front() = "坏树测测试试";
        blocked.stanza_same_boundary_pairs = "000";
        const auto skipped = worker.backend->rank(blocked, {});
        if (skipped.status != ModelStatus::success || skipped.candidates != blocked.candidates) return 11;
        auto same_boundary = request;
        same_boundary.candidates.erase(same_boundary.candidates.begin() + 1);
        same_boundary.stanza_same_boundary_pairs = "01";
        const auto permitted = worker.backend->rank(same_boundary, {});
        if (permitted.status != ModelStatus::success ||
            permitted.candidates != std::vector<std::string>{"中国大陆的事", "中国大路的事"}) return 12;
        auto slow = request;
        slow.candidates.front() = "超时测测试试";
        slow.timeout = 20ms;
        if (worker.backend->rank(slow, {}).status != ModelStatus::timeout) return 6;
        request.request_id = 2;
        const auto fresh = worker.backend->rank(request, {});
        if (fresh.request_id != 2 || fresh.status != ModelStatus::success ||
            fresh.candidates != ranked.candidates) return 7;
        request.candidates.front() = "坏树测测试试";
        if (worker.backend->rank(request, {}).status != ModelStatus::backend_error) return 8;
        request.candidates = {"你好", "你号"};
        const auto short_input = worker.backend->rank(request, {});
        if (short_input.status != ModelStatus::success || short_input.candidates != request.candidates) return 9;
    }
    return 0;
}
