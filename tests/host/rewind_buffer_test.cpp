#include "src/runtime/rewind_buffer.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

namespace {

int failures = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__,    \
                         __LINE__, #cond);                                 \
            failures++;                                                    \
        }                                                                  \
    } while (0)

using State = std::vector<uint8_t>;

void capture(rs::rewind::Buffer& b, const State& s) {
    std::memcpy(b.scratch(), s.data(), s.size());
    b.commit(uint32_t(s.size()));
}

bool matches(const rs::rewind::Buffer& b, const State& s) {
    return b.currentSize() == s.size() &&
           std::memcmp(b.current(), s.data(), s.size()) == 0;
}

void testRejectsTooSmall() {
    std::vector<uint32_t> mem(1024);
    rs::rewind::Buffer b;
    CHECK(!b.init(mem.data(), 4096, 4096, 8));
    CHECK(!b.init(mem.data(), 4096, 1000, 8, 4096));   /* ring too small */
    CHECK(!b.valid());
    CHECK(!b.stepBack(true));
}

void testBasicChain() {
    std::vector<uint32_t> mem(64 * 1024);
    rs::rewind::Buffer b;
    CHECK(b.init(mem.data(), uint32_t(mem.size() * 4), 1000, 64));
    std::vector<State> history;
    State s(1000, 0);
    for (int i = 0; i < 10; i++) {
        s[size_t(i * 37 % 1000)] = uint8_t(i + 1);
        history.push_back(s);
        capture(b, s);
    }
    CHECK(b.depth() == 9);
    CHECK(b.usedBytes() <= 9 * 16);   /* one changed word each */
    CHECK(b.stepBack(true));
    CHECK(matches(b, history[9]));
    for (int i = 8; i >= 0; i--) {
        CHECK(b.stepBack(false));
        CHECK(matches(b, history[size_t(i)]));
    }
    CHECK(!b.stepBack(false));
    CHECK(matches(b, history[0]));
    /* Small differences stay small. */
    b.clear();
    CHECK(!b.hasCurrent());
}

/* Random play: captures with sparse and dense changes and varying sizes,
 * interleaved with rewinds of random length. Every rewound state must
 * equal the reference, and eviction must keep the ring consistent. */
void testFuzz(uint32_t seed, uint32_t memBytes, uint32_t cap,
              uint32_t maxEntries) {
    std::mt19937 rng(seed);
    std::vector<uint32_t> mem(memBytes / 4);
    rs::rewind::Buffer b;
    CHECK(b.init(mem.data(), memBytes, cap, maxEntries));
    std::vector<State> history;   /* history.back() == newest */
    State s(cap);
    for (auto& v : s) v = uint8_t(rng());
    int maxDepth = 0;
    for (int round = 0; round < 3000; round++) {
        const int action = int(rng() % 10);
        if (action < 8) {
            const uint32_t size = cap - (rng() % 8 == 0 ? rng() % 64 : 0);
            State next = s;
            next.resize(size);
            const int mode = int(rng() % 10);
            const int edits = mode == 0 ? int(size) : mode < 3 ? 200 : 6;
            for (int e = 0; e < edits; e++)
                next[rng() % size] = uint8_t(rng());
            s = next;
            s.resize(cap, 0);
            history.push_back(next);
            capture(b, next);
            if (int(b.depth()) > maxDepth) maxDepth = int(b.depth());
            CHECK(b.depth() + 1 <= history.size());
            CHECK(b.usedBytes() <= b.ringBytes());
        } else if (!history.empty()) {
            const int steps = 1 + int(rng() % 12);
            CHECK(b.stepBack(true));
            CHECK(matches(b, history.back()));
            for (int k = 0; k < steps; k++) {
                const uint32_t before = b.depth();
                const bool moved = b.stepBack(false);
                CHECK(moved == (before > 0));
                CHECK(before < history.size());
                if (!moved) break;
                history.pop_back();
                CHECK(matches(b, history.back()));
            }
            s = history.back();
            s.resize(cap, 0);
        }
    }
    CHECK(maxDepth > 4);
    /* Drain: everything still reachable rebuilds exactly. */
    CHECK(b.stepBack(true));
    while (b.stepBack(false)) {
        history.pop_back();
        CHECK(matches(b, history.back()));
    }
}

}  // namespace

int main() {
    testRejectsTooSmall();
    testBasicChain();
    for (uint32_t seed = 1; seed <= 6; seed++) {
        testFuzz(seed, 256 * 1024, 4096, 512);   /* bytes evict first */
        testFuzz(seed + 100, 2 * 1024 * 1024, 2048, 16);  /* index full */
        testFuzz(seed + 200, 96 * 1024, 4100, 64);  /* odd size, tight */
        /* Ring smaller than one whole difference: dense changes restart
         * the history, sparse ones still build it up. */
        testFuzz(seed + 300, 2 * 8192 + 12 * 64 + 6000, 8192, 64);
    }
    if (failures) {
        std::fprintf(stderr, "rewind_buffer_test: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("rewind_buffer_test: ok\n");
    return 0;
}
