// WebSocket session implementation (Plan 3 Task 5).
#include "server/ws_session.hpp"

#include <boost/beast/websocket/ssl.hpp>

#include <algorithm>
#include <cctype>
#include <string_view>
#include <utility>
#include <vector>

#include "herald/messages.hpp"
#include "server/log.hpp"
#include "server/wire.hpp"

namespace server {

namespace http = beast::http;           // from <boost/beast/http.hpp>
namespace websocket = beast::websocket; // from <boost/beast/websocket.hpp>

namespace {

// How often the idle deadline is checked in wall time; the deadline itself
// is computed on the injected clock, so tests advance time without sleeps.
constexpr std::int64_t kIdleCheckQuantumMs = 100;
constexpr std::int64_t kMsPerSecond = 1000;
constexpr std::int64_t kRateWindowMs = 60 * kMsPerSecond;
// Receipts one msg.deliver grants (see send() and admitAckBudget): the
// client answers a delivered message with msg.ack-delivered and, while the
// conversation is open on screen, with msg.ack-read too.
constexpr std::int64_t kReceiptsPerDeliver = 2;
// Close reasons are peer-controlled text: capped and stripped to printable
// characters so nothing can ride into the log through them.
constexpr std::size_t kMaxCloseReasonLogChars = 80;
// The wire anchor for outgoing msg.deliver frames: the serialization is
// fixed (herald::serialize writes "v","type",... in order) and quotes
// inside string values are escaped, so this byte sequence can only be the
// type field itself.
constexpr std::string_view kDeliverTypeAnchor = R"("type":"msg.deliver")";
// The receipt envelope family with its own per-session budget (see
// admitAckBudget).
constexpr std::string_view kAckTypePrefix = "msg.ack-";

auto errorEnvelope(const std::string &code, const std::string &detail,
                   std::int64_t nowMs) -> std::string {
    const auto envelope =
        makeEnvelope(herald::kTypeSessionError,
                     herald::SessionError{code, detail}.toBody(), nowMs);
    return toWire(envelope);
}

auto sanitizeCloseReason(std::string reason) -> std::string {
    reason.resize(std::min(reason.size(), kMaxCloseReasonLogChars));
    for (auto &byte : reason) {
        if (byte == '"') {
            byte = '\'';
        } else if (byte == '\\') {
            byte = '/';
        } else if (std::iscntrl(static_cast<unsigned char>(byte)) != 0) {
            byte = '?';
        }
    }
    return reason;
}

// The "code/reason" half of the ws_closed detail; a missing close frame is
// "-/-".
auto closeField(unsigned short code, std::string reason) -> std::string {
    return std::to_string(code) + "/\"" +
           sanitizeCloseReason(std::move(reason)) + "\"";
}

} // namespace

WsSession::WsSession(Stream stream,
                     const http::request<http::string_body> &upgradeRequest,
                     Device device, const Limits &limits, Clock nowMs, Hub &hub,
                     // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
                     ProtocolSink &callSink, ProtocolSink &msgSink)
    : stream_(std::move(stream)), upgradeRequest_(upgradeRequest),
      device_(std::move(device)), limits_(limits), nowMs_(std::move(nowMs)),
      hub_(hub), callSink_(callSink), msgSink_(msgSink),
      idleTimer_(stream_.get_executor()), lastActivityMs_(nowMs_()) {}

WsSession::~WsSession() noexcept { // NOLINT(bugprone-exception-escape)
    static_cast<void>(idleTimer_.cancel());
}

void WsSession::run() {
    // Protocol v1 is text-only and bounded by the envelope size cap; a
    // bigger frame fails the read with message_too_big (close 1009).
    stream_.read_message_max(herald::kMaxEnvelopeBytes);
    // The upgrade request bytes were consumed by the HTTP session, so the
    // accept is given the request explicitly (the no-argument form would
    // wait for another request and never complete).
    stream_.async_accept(
        upgradeRequest_,
        beast::bind_front_handler(&WsSession::onAccept, shared_from_this()));
}

void WsSession::onAccept(beast::error_code errorCode) {
    if (errorCode) {
        drop();
        return;
    }
    // The hub registration (and its presence broadcast) must happen only
    // after the upgrade response is out: frames before the handshake would
    // corrupt the server-side WebSocket state.
    hub_.attach(device_, this);
    armIdleTimer();
    doRead();
}

void WsSession::doRead() {
    stream_.async_read(
        readBuffer_,
        beast::bind_front_handler(&WsSession::onRead, shared_from_this()));
}

void WsSession::onRead(beast::error_code errorCode,
                       std::size_t /*bytesTransferred*/) {
    if (errorCode) {
        if (errorCode == websocket::error::message_too_big) {
            close(kWsCloseTooBig);
            return;
        }
        drop();
        return;
    }
    if (stream_.got_binary()) {
        close(kWsCloseUnsupportedData);
        return;
    }
    lastActivityMs_ = nowMs_();
    const auto wire = beast::buffers_to_string(readBuffer_.data());
    readBuffer_.consume(readBuffer_.size());
    handleWire(wire);
    if (!closing_ && !dropping_) {
        doRead();
    }
}

void WsSession::handleWire(std::string_view wire) {
    const std::int64_t now = nowMs_();
    const auto result = herald::parseEnvelope(wire);
    // Per-connection envelope budget (spec 4.5: per-connection message
    // rate limit): every received envelope counts against the shared
    // window - except msg.ack-* receipts, which answer to their own
    // budget: a grant per delivery, else a window of their own (see
    // admitAckBudget) - and an over-budget envelope is told and closed
    // 4002. The parse runs first because only a parsed envelope can show
    // the receipt type; unparsed garbage still burns the shared window.
    const auto &parsedEnvelope = result.envelope;
    const bool isAck = parsedEnvelope.has_value() &&
                       parsedEnvelope->type.rfind(kAckTypePrefix, 0) == 0;
    if (isAck ? !admitAckBudget(now) : !admitSharedBudget(now)) {
        return;
    }
    if (result.unsupportedVersion) {
        static_cast<void>(send(errorEnvelope("unsupported_version", "", now)));
        close(kWsCloseNormal);
        return;
    }
    if (!result.errors.empty()) {
        const auto &first = result.errors.front();
        static_cast<void>(send(errorEnvelope(
            "invalid_envelope", first.path + ": " + first.message, now)));
        return;
    }
    if (!result.envelope.has_value()) {
        return;
    }
    const auto &envelope = *result.envelope;
    if (envelope.type == herald::kTypeSessionPing) {
        static_cast<void>(send(toWire(makeEnvelope(
            herald::kTypeSessionPong, nlohmann::json::object(), now))));
        return;
    }
    if (envelope.type == herald::kTypeSessionHello) {
        std::vector<herald::ValidationError> helloErrors;
        const auto hello =
            herald::SessionHello::fromBody(envelope.body, helloErrors);
        if (!hello.has_value() || hello->user != device_.user) {
            static_cast<void>(send(errorEnvelope("hello_mismatch", "", now)));
            close(kWsCloseHelloMismatch);
        }
        return;
    }
    if (envelope.type == herald::kTypePresenceChanged) {
        return; // presence is server-owned
    }
    if (envelope.type.rfind("call.", 0) == 0 ||
        envelope.type.rfind("file.", 0) == 0) {
        callSink_.onEnvelope(device_.user, envelope, device_.id);
        return;
    }
    if (envelope.type.rfind("msg.", 0) == 0) {
        msgSink_.onEnvelope(device_.user, envelope, device_.id);
    }
}

auto WsSession::send(std::string_view wire) -> bool {
    {
        const std::scoped_lock lock(writeMutex_);
        if (closing_ || dropping_) {
            return false;
        }
        outgoing_.emplace_back(wire);
        // Each msg.deliver handed to this session grants the receipts the
        // real client answers it with (see admitAckBudget): one
        // msg.ack-delivered, plus one msg.ack-read while the conversation
        // is open on screen. Duplicates are never re-acked (sends are
        // idempotent by id), so a post-offline replay of any size is never
        // rate-limited. The wire is server-built and the anchor cannot
        // appear inside a JSON string value (quotes are escaped there),
        // so the scan is exact.
        if (wire.find(kDeliverTypeAnchor) != std::string::npos) {
            ackBudget_ += kReceiptsPerDeliver;
        }
        if (writing_) {
            return true;
        }
        writing_ = true;
    }
    doWrite();
    return true;
}

void WsSession::doWrite() {
    {
        const std::scoped_lock lock(writeMutex_);
        if (outgoing_.empty()) {
            writing_ = false;
            return;
        }
        // pending_ owns the bytes until the write completes.
        pending_ = std::move(outgoing_.front());
        outgoing_.pop_front();
    }
    auto self = shared_from_this();
    stream_.text(true);
    stream_.async_write(
        asio::buffer(pending_),
        [self, this](beast::error_code errorCode, std::size_t) -> void {
            if (errorCode) {
                drop();
                return;
            }
            bool startClose = false;
            {
                const std::scoped_lock lock(writeMutex_);
                if (outgoing_.empty()) {
                    writing_ = false;
                    // Close only after the write queue drained: beast
                    // forbids an async_close while a write is outstanding
                    // (it would drop the close frame).
                    startClose = closing_;
                }
            }
            if (startClose) {
                doClose();
                return;
            }
            doWrite();
        });
}

// Admits one envelope to a sliding 60 s window - entries at or below
// now - kRateWindowMs expire first; false when the window is full. Both
// budgets hold limits.envelopesPerMinute envelopes.
auto WsSession::admitToWindow(std::deque<std::int64_t> &window,
                              std::int64_t now) const -> bool {
    while (!window.empty() && window.front() <= now - kRateWindowMs) {
        window.pop_front();
    }
    if (static_cast<std::int64_t>(window.size()) >=
        limits_.envelopesPerMinute) {
        return false;
    }
    window.push_back(now);
    return true;
}

// The shared budget: admits one envelope to the sliding window; an
// over-budget envelope is told and closed 4002 (spec 4.5).
auto WsSession::admitSharedBudget(std::int64_t now) -> bool {
    if (!admitToWindow(rateWindow_, now)) {
        static_cast<void>(send(errorEnvelope("rate_limited", "", now)));
        close(kWsCloseRateLimited);
        return false;
    }
    return true;
}

// The receipt budget. Every msg.deliver this session was sent grants
// kReceiptsPerDeliver receipts (see send()), every received msg.ack-*
// spends one; unused grants accumulate (an unread backlog). A receipt
// without a grant is nothing unusual either - the msg.ack-read of a
// conversation opened without a fresh delivery, a duplicate or stale ack -
// so it is admitted through the session's own window of
// limits.envelopesPerMinute ungranted receipts per 60 s and processed
// normally; the first receipt beyond that window is told and closed 4002,
// which bounds receipt floods at the shared budget's size per minute.
// Receipts never touch the shared window: a post-offline replay is
// answered with both receipts per delivered message, and the shared
// window would close a well-behaved client in the middle of that burst.
auto WsSession::admitAckBudget(std::int64_t now) -> bool {
    {
        const std::scoped_lock lock(writeMutex_);
        if (ackBudget_ > 0) {
            --ackBudget_;
            return true;
        }
    }
    // Only the io thread gets here (handleWire), as for rateWindow_.
    if (!admitToWindow(ackWindow_, now)) {
        static_cast<void>(send(errorEnvelope("rate_limited", "", now)));
        close(kWsCloseRateLimited);
        return false;
    }
    return true;
}

void WsSession::close(unsigned short code) {
    bool startClose = false;
    {
        const std::scoped_lock lock(writeMutex_);
        if (closing_) {
            return;
        }
        closing_ = true;
        pendingCloseCode_ = code;
        // The handshake deadline starts when the close is committed: the
        // idle timer keeps polling while closing_ and tears the session
        // down when the peer never answers (kWsCloseHandshakeTimeoutMs).
        closeDeadlineMs_ = nowMs_() + kWsCloseHandshakeTimeoutMs;
        startClose = !writing_;
    }
    if (startClose) {
        doClose();
    }
}

void WsSession::doClose() {
    auto self = shared_from_this();
    // Every close that starts inside onRead (rate limit, unsupported
    // version, hello mismatch, an oversized or binary frame) leaves no read
    // outstanding, so the close handshake is the session's last owner: its
    // completion is the only place the drop path can still run. Skipping it
    // destroyed the session while the hub kept it as the user's live
    // socket, and the next attach locked the write mutex of freed memory.
    // drop() is idempotent for the sessions whose read or write failed
    // first.
    stream_.async_close(websocket::close_reason(pendingCloseCode_),
                        [self, this](beast::error_code errorCode) -> void {
                            // beast reports a finished handshake with a
                            // clean error code and the peer's close frame
                            // in reason(); anything else is a stream error
                            // (including the peer going away mid-close).
                            // Only a live session is reclassified: an
                            // earlier drop() already wrote the log line.
                            if (!dropping_) {
                                if (errorCode) {
                                    closeEnd_ = "stream_error";
                                    closeEndMessage_ = errorCode.message();
                                } else {
                                    closeEnd_ = "completed";
                                }
                            }
                            self->drop();
                        });
}

void WsSession::armIdleTimer() {
    idleTimer_.expires_after(std::chrono::milliseconds(kIdleCheckQuantumMs));
    auto self = shared_from_this();
    idleTimer_.async_wait(
        [self](beast::error_code) -> void { self->checkIdle(); });
}

void WsSession::checkIdle() {
    if (dropping_) {
        return;
    }
    if (closing_) {
        // A close handshake in flight: unlike before, the session keeps
        // polling. A peer that never answers the close frame used to hold
        // the hub's live-socket slot (and the connection) until the socket
        // itself died - async_close waits for the peer's close frame
        // indefinitely. The deadline is the injected clock's
        // kWsCloseHandshakeTimeoutMs, clearly shorter than the idle
        // timeout, so the ending is forced here instead.
        if (nowMs_() >= closeDeadlineMs_) {
            closeEnd_ = "close_deadline";
            // Closing the lowest layer aborts the pending async_close; its
            // completion handler then only releases the session (drop()
            // is idempotent and already classified).
            boost::system::error_code ignored;
            // The lint matches the POSIX ::close by name; this asio close
            // returns nothing.
            // NOLINTNEXTLINE(bugprone-unused-return-value)
            stream_.next_layer().lowest_layer().close(ignored);
            drop();
            return;
        }
        armIdleTimer();
        return;
    }
    const std::int64_t idleDeadline =
        lastActivityMs_ +
        (static_cast<std::int64_t>(limits_.idleTimeoutSec) * kMsPerSecond);
    if (nowMs_() >= idleDeadline) {
        static_cast<void>(send(errorEnvelope("idle_timeout", "", nowMs_())));
        close(kWsCloseNormal);
        armIdleTimer();
        return;
    }
    armIdleTimer();
}

void WsSession::drop() {
    if (dropping_) {
        return;
    }
    dropping_ = true;
    logClosed();
    idleTimer_.cancel();
    hub_.detach(device_, this);
    callSink_.onSocketDrop(device_.user);
    msgSink_.onSocketDrop(device_.user);
}

// One ws_closed line per session end (spec 6: operational events without
// secrets): the close code and reason the server sent, the ones received
// from the peer, and how the handshake ended. The user name identifies the
// session the way invite_created already does. Peer-controlled reason
// text may carry credentials or message contents and must not be logged.
void WsSession::logClosed() {
    std::string sent = "-/-";
    {
        const std::scoped_lock lock(writeMutex_);
        if (closing_) {
            // beast sends the code with an empty reason string.
            sent = closeField(pendingCloseCode_, "");
        }
    }
    std::string recv = "-/-";
    // reason() carries the peer's close frame once one arrived; its
    // operator bool tells a close frame apart from "nothing received".
    const auto &peerReason = stream_.reason();
    if (peerReason) {
        recv = closeField(peerReason.code,
                          peerReason.reason.empty() ? "" : "[redacted]");
    }
    std::string detail = "user=" + device_.user + " sent=" + sent +
                         " recv=" + recv + " end=" + closeEnd_;
    if (!closeEndMessage_.empty()) {
        detail += " err=\"" + sanitizeCloseReason(closeEndMessage_) + "\"";
    }
    logEvent("ws_closed", detail);
}

} // namespace server
