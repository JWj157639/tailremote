#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace tv::annotation {

enum class Kind : uint8_t { Ignore, Request, Begin, Points, End, Control };
enum class Tool : uint8_t { Pen = 0, Highlighter = 1, Arrow = 2 };
enum class Control : uint8_t { Undo = 0, Clear = 1, Exit = 2 };
enum class Status : uint8_t { Approved = 0, Rejected = 1, Timeout = 2, Revoked = 3, Fallback = 4 };

constexpr uint8_t kOpRequest = 0x0Eu;
constexpr uint8_t kOpBegin = 0x0Au;
constexpr uint8_t kOpPoints = 0x0Bu;
constexpr uint8_t kOpEnd = 0x0Cu;
constexpr uint8_t kOpControl = 0x0Du;
constexpr uint8_t kOpStatus = 0x17u;
constexpr size_t kMaxPointsPerFrame = 60;

struct Point {
    uint16_t x = 0;
    uint16_t y = 0;
};

struct Frame {
    Kind kind = Kind::Ignore;
    uint16_t strokeId = 0;
    Tool tool = Tool::Pen;
    uint8_t colorIdx = 0;
    uint16_t width = 1;
    uint16_t x = 0;
    uint16_t y = 0;
    Control control = Control::Clear;
    std::vector<Point> points;
};

struct Stroke {
    Tool tool = Tool::Pen;
    uint8_t colorIdx = 0;
    uint16_t width = 1;
    std::vector<Point> points;
};

// Returns false and leaves `out` as Kind::Ignore for malformed or unrelated frames.
// Callers must only accept frames whose kind is not Ignore.
bool decode(const uint8_t* data, size_t len, Frame& out);
std::vector<uint8_t> encodeStatus(Status code, uint8_t detail = 0);

} // namespace tv::annotation
