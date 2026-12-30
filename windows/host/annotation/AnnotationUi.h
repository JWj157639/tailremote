#pragma once
#include "Protocol.h"
#include <cstdint>
#include <functional>
#include <thread>
#include <vector>
#include <windows.h>

namespace Gdiplus { class Graphics; class Pen; struct PointF; }

namespace tv { class Session; }

namespace tv::annotation {

class Controller;

// Dedicated Win32 UI thread owning the permission prompt and the transparent
// click-through annotation window. All public methods except post()/shutdown()
// must be called on this UI thread (typically through post()).
class AnnotationUi {
public:
    explicit AnnotationUi(Controller& controller);
    ~AnnotationUi();
    void post(std::function<void()> fn);
    void shutdown();

    void showPrompt(RECT bounds);
    void showStatus(RECT bounds);
    void applyFrame(const Frame& frame);
    void reset();
    void resetStrokes(RECT bounds);

private:
    void ensureStarted();
    void threadMain();
    void registerClasses();
    void closeWindows();
    void setPromptMode(bool statusMode);
    void placeStatusCorner();
    bool ensureOverlay(RECT bounds);
    void applyAffinity();
    void clearSurface();
    void fullRedraw();
    void flushPendingPoints();
    void updateDirty(const RECT& dirty);
    void drawStroke(Gdiplus::Graphics& g, const Stroke& stroke, RECT bounds);
    void drawRange(Gdiplus::Graphics& g, const Stroke& stroke, RECT bounds, size_t from, size_t to);
    std::vector<Gdiplus::PointF> toPixels(const Stroke& stroke, RECT bounds, size_t from, size_t to,
                                          RECT* dirtyOut);

    static LRESULT CALLBACK promptProc(HWND window, UINT msg, WPARAM w, LPARAM l);

    Controller& controller_;
    std::thread thread_;
    DWORD threadId_ = 0;
    HANDLE ready_ = nullptr;

    HWND prompt_ = nullptr;
    HWND overlay_ = nullptr;
    HWND textLabel_ = nullptr;
    HWND countdownLabel_ = nullptr;
    HWND approveBtn_ = nullptr;
    HWND rejectBtn_ = nullptr;

    HBITMAP dib_ = nullptr;
    HDC memDc_ = nullptr;
    HGDIOBJ prevBitmap_ = nullptr;
    void* bits_ = nullptr;
    std::vector<uint8_t> backing_;
    int width_ = 0;
    int height_ = 0;
    ULONG_PTR gdiplusToken_ = 0;

    uint64_t deadlineMs_ = 0;
    RECT bounds_{};
    std::vector<Stroke> strokes_;
    Stroke active_;
    bool hasActive_ = false;
    uint16_t activeId_ = 0;
    size_t activeDrawn_ = 0;
    size_t totalPoints_ = 0;
    bool statusMode_ = false;
};

} // namespace tv::annotation
