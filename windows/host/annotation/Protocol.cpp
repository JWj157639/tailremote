#include "Protocol.h"

namespace tv::annotation {
namespace {

uint16_t readLE16(const uint8_t* p) {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8));
}

} // namespace

bool decode(const uint8_t* data, size_t len, Frame& out) {
    out = Frame{};
    if (!data || len == 0) return false;
    const uint8_t op = data[0];
    if (op == kOpRequest) {
        if (len != 1) return false;
        out.kind = Kind::Request;
        return true;
    }
    if (op == kOpBegin) {
        if (len != 11) return false;
        const uint8_t tool = data[3];
        const uint8_t colorIdx = data[4];
        const uint16_t width = readLE16(data + 5);
        if (tool > static_cast<uint8_t>(Tool::Arrow) || colorIdx > 7 || width < 1 || width > 64) return false;
        out.kind = Kind::Begin;
        out.strokeId = readLE16(data + 1);
        out.tool = static_cast<Tool>(tool);
        out.colorIdx = colorIdx;
        out.width = width;
        out.x = readLE16(data + 7);
        out.y = readLE16(data + 9);
        return true;
    }
    if (op == kOpPoints) {
        if (len < 4) return false;
        const uint8_t count = data[3];
        if (count == 0 || count > kMaxPointsPerFrame || len != 4u + static_cast<size_t>(count) * 4u) return false;
        out.kind = Kind::Points;
        out.strokeId = readLE16(data + 1);
        out.points.reserve(count);
        for (uint8_t i = 0; i < count; ++i) {
            const size_t off = 4u + static_cast<size_t>(i) * 4u;
            out.points.push_back({readLE16(data + off), readLE16(data + off + 2)});
        }
        return true;
    }
    if (op == kOpEnd) {
        if (len != 3) return false;
        out.kind = Kind::End;
        out.strokeId = readLE16(data + 1);
        return true;
    }
    if (op == kOpControl) {
        if (len != 2 || data[1] > static_cast<uint8_t>(Control::Exit)) return false;
        out.kind = Kind::Control;
        out.control = static_cast<Control>(data[1]);
        return true;
    }
    return false;
}

std::vector<uint8_t> encodeStatus(Status code, uint8_t detail) {
    return {kOpStatus, static_cast<uint8_t>(code), detail};
}

} // namespace tv::annotation
