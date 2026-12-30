#include "Controller.h"
#include "AnnotationUi.h"
#include "../rtc/Session.h"

namespace tv::annotation {

Controller& Controller::instance() {
    static Controller ctrl;
    return ctrl;
}

Controller::Controller() = default;

Controller::~Controller() {
    if (ui_) ui_->shutdown();
}

AnnotationUi& Controller::ui() {
    if (!ui_) ui_ = std::make_unique<AnnotationUi>(*this);
    return *ui_;
}

void Controller::sendStatus(Session* session, Status code) {
    if (session) session->sendBinary(encodeStatus(code));
}

void Controller::onFrame(Session* session, const uint8_t* data, size_t len) {
    Frame frame;
    if (!decode(data, len, frame) || frame.kind == Kind::Ignore) return;
    AnnotationUi* targetUi = nullptr;
    {
        std::lock_guard lock(mutex_);
        if (frame.kind == Kind::Request) {
            if (state_ != State::Idle) return;
            state_ = State::Pending;
            owner_ = session;
            const RECT bounds = session->displayBounds();
            auto& u = ui();
            targetUi = &u;
            targetUi->post([&u, bounds] { u.showPrompt(bounds); });
            return;
        }
        if (state_ != State::Approved || owner_ != session) return;
        if (frame.kind == Kind::Control && frame.control == Control::Exit) {
            state_ = State::Idle;
            owner_ = nullptr;
            targetUi = ui_.get();
            if (targetUi) targetUi->post([targetUi] { targetUi->reset(); });
            return;
        }
        if (frame.kind == Kind::Begin || frame.kind == Kind::Points ||
            frame.kind == Kind::End || frame.kind == Kind::Control) {
            targetUi = ui_.get();
            if (targetUi) targetUi->post([targetUi, frame] { targetUi->applyFrame(frame); });
        }
    }
}

void Controller::releaseSession(Session* session) {
    std::lock_guard lock(mutex_);
    if (owner_ != session) return;
    state_ = State::Idle;
    owner_ = nullptr;
    if (ui_) {
        auto* targetUi = ui_.get();
        targetUi->post([targetUi] { targetUi->reset(); });
    }
}

void Controller::clearForDisplayChange(Session* session) {
    RECT bounds{};
    {
        std::lock_guard lock(mutex_);
        if (state_ != State::Approved || owner_ != session || !ui_) return;
        bounds = session->displayBounds();
        auto* targetUi = ui_.get();
        targetUi->post([targetUi, bounds] { targetUi->resetStrokes(bounds); });
    }
}

void Controller::onApprove() {
    std::lock_guard lock(mutex_);
    if (state_ != State::Pending || !owner_) return;
    state_ = State::Approved;
    Session* session = owner_;
    RECT bounds = session->displayBounds();
    sendStatus(session, Status::Approved);
    if (ui_) {
        auto* targetUi = ui_.get();
        targetUi->post([targetUi, bounds] { targetUi->showStatus(bounds); });
    }
}

void Controller::onReject(Status reason) {
    std::lock_guard lock(mutex_);
    if (state_ != State::Pending || !owner_) return;
    Session* session = owner_;
    state_ = State::Idle;
    owner_ = nullptr;
    sendStatus(session, reason);
}

void Controller::onRevoke() {
    std::lock_guard lock(mutex_);
    if (state_ != State::Approved || !owner_) return;
    Session* session = owner_;
    state_ = State::Idle;
    owner_ = nullptr;
    sendStatus(session, Status::Revoked);
    if (ui_) {
        auto* targetUi = ui_.get();
        targetUi->post([targetUi] { targetUi->reset(); });
    }
}

void Controller::notifyFallback() {
    std::lock_guard lock(mutex_);
    if (state_ == State::Approved && owner_) sendStatus(owner_, Status::Fallback);
}

} // namespace tv::annotation
