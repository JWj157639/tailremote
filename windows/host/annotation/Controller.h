#pragma once
#include "Protocol.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>

namespace tv { class Session; }

namespace tv::annotation {

class AnnotationUi;

// Process-wide coordinator for remote annotation (1:1 owner session).
// All access to owner_ / state_ is serialized by mutex_; UI decisions and
// session teardown both go through this mutex to avoid use-after-free of Session*.
class Controller {
public:
    static Controller& instance();

    void onFrame(Session* session, const uint8_t* data, size_t len);
    void releaseSession(Session* session);
    void clearForDisplayChange(Session* session);

    // Called from the annotation UI thread.
    void onApprove();
    void onReject(Status reason);
    void onRevoke();
    void notifyFallback();

private:
    Controller();
    ~Controller();
    Controller(const Controller&) = delete;
    Controller& operator=(const Controller&) = delete;

    void sendStatus(Session* session, Status code);
    AnnotationUi& ui();

    std::mutex mutex_;
    enum class State { Idle, Pending, Approved };
    State state_ = State::Idle;
    Session* owner_ = nullptr;
    std::unique_ptr<AnnotationUi> ui_;
};

} // namespace tv::annotation
