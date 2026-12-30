#include "../host/annotation/Protocol.h"

#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace tv::annotation;

static int g_checks = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_checks;                                                                      \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            std::exit(1);                                                                \
        }                                                                                \
    } while (0)

static std::vector<uint8_t> fromHex(const char* s) {
    std::vector<uint8_t> out;
    for (; s[0] && s[1]; s += 2) {
        auto nibble = [](char c) -> uint8_t {
            if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
            if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(c - 'a' + 10);
            if (c >= 'A' && c <= 'F') return static_cast<uint8_t>(c - 'A' + 10);
            return 0xFFu;
        };
        out.push_back(static_cast<uint8_t>((nibble(s[0]) << 4) | nibble(s[1])));
    }
    return out;
}

static void testGoldenVectors() {
    Frame f;
    auto request = fromHex("0e");
    CHECK(decode(request.data(), request.size(), f));
    CHECK(f.kind == Kind::Request);

    auto begin = fromHex("0a341201030c0000100020");
    CHECK(decode(begin.data(), begin.size(), f));
    CHECK(f.kind == Kind::Begin);
    CHECK(f.strokeId == 0x1234u);
    CHECK(f.tool == Tool::Highlighter);
    CHECK(f.colorIdx == 3);
    CHECK(f.width == 12);
    CHECK(f.x == 0x1000u);
    CHECK(f.y == 0x2000u);

    auto points = fromHex("0b3412020010002000220030");
    CHECK(decode(points.data(), points.size(), f));
    CHECK(f.kind == Kind::Points);
    CHECK(f.strokeId == 0x1234u);
    CHECK(f.points.size() == 2);
    CHECK(f.points[0].x == 0x1000u && f.points[0].y == 0x2000u);
    CHECK(f.points[1].x == 0x2200u && f.points[1].y == 0x3000u);

    auto end = fromHex("0c3412");
    CHECK(decode(end.data(), end.size(), f));
    CHECK(f.kind == Kind::End);
    CHECK(f.strokeId == 0x1234u);

    auto undo = fromHex("0d00");
    CHECK(decode(undo.data(), undo.size(), f));
    CHECK(f.kind == Kind::Control && f.control == Control::Undo);
    auto clear = fromHex("0d01");
    CHECK(decode(clear.data(), clear.size(), f));
    CHECK(f.kind == Kind::Control && f.control == Control::Clear);
    auto exit = fromHex("0d02");
    CHECK(decode(exit.data(), exit.size(), f));
    CHECK(f.kind == Kind::Control && f.control == Control::Exit);
}

static void testRejections() {
    Frame f;
    const char* invalid[] = {
        "", "0a341201030c000010", "0a341203030c0000100020",
        "0a341201000000100020", "0a341201004100100020",
        "0b3412010010002000", "0b341200", "0b34123d0000100020",
        "0c341", "0d03", "0e00", "01000000000000000000", "170000",
    };
    for (const char* hex : invalid) {
        auto bytes = fromHex(hex);
        CHECK(!decode(bytes.data(), bytes.size(), f));
        CHECK(f.kind == Kind::Ignore);
    }
    CHECK(!decode(nullptr, 0, f));
}

static void testMaxPointsFrame() {
    std::vector<uint8_t> frame(4u + kMaxPointsPerFrame * 4u, 0);
    frame[0] = kOpPoints;
    frame[1] = 0x34;
    frame[2] = 0x12;
    frame[3] = static_cast<uint8_t>(kMaxPointsPerFrame);
    Frame f;
    CHECK(decode(frame.data(), frame.size(), f));
    CHECK(f.points.size() == kMaxPointsPerFrame);
    frame.push_back(0);
    CHECK(!decode(frame.data(), frame.size(), f));
}

static void testEncodeStatus() {
    auto approved = encodeStatus(Status::Approved);
    CHECK(approved.size() == 3);
    CHECK(approved[0] == kOpStatus && approved[1] == 0 && approved[2] == 0);
    auto fallback = encodeStatus(Status::Fallback, 1);
    CHECK(fallback.size() == 3);
    CHECK(fallback[0] == kOpStatus && fallback[1] == 4 && fallback[2] == 1);
}

int main() {
    testGoldenVectors();
    testRejections();
    testMaxPointsFrame();
    testEncodeStatus();
    std::printf("test_annotation_protocol: PASS (%d checks)\n", g_checks);
    return 0;
}
