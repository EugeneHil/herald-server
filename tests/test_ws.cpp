// WebSocket session integration tests (Plan 3 Task 5): real TLS + WebSocket
// upgrade against the listener on an ephemeral port; a sync Beast WebSocket
// client in this file talks to it. Clocks injectable: idle and rate checks
// advance time explicitly, no sleeps (the idle timer polls every 100 ms).
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <nlohmann/json.hpp>

#include "herald/messages.hpp"
#include "herald/sha256.hpp"
#include "server/http.hpp"
#include "server/hub.hpp"
#include "server/log.hpp"
#include "server/messaging.hpp"
#include "server/ws_session.hpp"
#include "util/test_cert.hpp"

namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
namespace asio = boost::asio;
namespace ssl = asio::ssl;
using asio::ip::tcp;

namespace {

constexpr std::int64_t kBaseMs = 1790000000000;
constexpr std::int64_t kSecondMs = 1000;
constexpr std::int64_t kIdleTimeoutSec = 1; // fixture override, tiny on purpose
constexpr std::int64_t kIdleAdvanceMs = 5 * kSecondMs;
constexpr std::size_t kOversizeExtraBytes = 1024;
// One more than the shared budget can take (600/min default): a backlog of
// this size is answered with TWO receipts per message (delivered and read),
// a burst that must NOT trip any budget.
constexpr int kAckStormMessages = 700;
// The envelopesPerMinute of the tests that fill the ungranted receipt
// window quickly; it bounds the shared window just the same.
constexpr int kTinyBudget = 3;
// The length of the rate windows (shared and ungranted receipts): entries
// this old expire.
constexpr std::int64_t kRateWindowMs = 60 * kSecondMs;
// Deliveries seeded for the test that spends the grants first.
constexpr int kDeliveredMessages = 3;
constexpr int kDropPollLimit = 50;
constexpr auto kDropPollQuantum = std::chrono::milliseconds(10);
// Bounds every WsClient read: without it, a server that stops answering
// (the regression the tests guard against) would hang the test. A socket
// receive timeout is not enough - asio SSL synchronous reads spin on
// EAGAIN and ignore it - so reads are asynchronous with a steady_timer.
constexpr auto kReceiveTimeout = std::chrono::seconds(5);
// The ack-storm pong budget. The storm's pong waits behind the server's
// serial drain of the backlog: the session reads and handles envelopes
// strictly in order, every receipt is its own durable SQLite commit, and
// receipts are forwarded to the peer only - so the storm client cannot
// observe the drain's progress and its pong deadline has to cover the
// whole drain (2 * kAckStormMessages commits). The kReceiveTimeout guard
// is sized for one message exchange, not for thousands of commits on a
// runner with slow storage: the one CI failure of this suite was exactly
// this guard firing mid-drain (an empty read after 5 s, no rate-limit
// close - the receipts fit their grants). Give the storm pong its own
// storm-scaled budget instead of relaxing the guard everywhere: 40 ms
// per receipt (25 durable commits/s, an order of magnitude slower than
// the slowest runner observed) on top of the plain receive timeout.
constexpr auto kStormReceiptBudget = std::chrono::milliseconds(40);
constexpr auto kStormPongTimeout =
    (std::chrono::milliseconds(kReceiveTimeout) +
     2 * kStormReceiptBudget * kAckStormMessages);

// The database path for a test, with any previous files removed first (the
// fixture's Store must open a fresh file; deleting it after opening would
// break the connection).
auto freshWsDbPath(const std::string &name) -> std::string {
    const auto dbPath =
        std::string(::testing::TempDir()) + "herald-ws-" + name + ".db";
    for (const auto *const suffix : {"", "-wal", "-shm"}) {
        std::error_code ignored;
        std::filesystem::remove(dbPath + suffix, ignored);
    }
    return dbPath;
}

// Fixed clock moved explicitly by the test.
class FakeClock {
  public:
    // Atomic: the io thread ticks while the test thread advances, so the
    // harness adds no data race of its own.
    [[nodiscard]] auto tick() const -> std::int64_t {
        return nowMs_.load(std::memory_order_relaxed);
    }
    void advance(std::int64_t deltaMs) {
        nowMs_.store(nowMs_.load(std::memory_order_relaxed) + deltaMs,
                     std::memory_order_relaxed);
    }

  private:
    // Atomic: the io thread ticks while the test thread advances.
    std::atomic<std::int64_t> nowMs_{kBaseMs};
};

// A WebSocket client over TLS with a bearer token. Reads are asynchronous
// with a steady_timer bound (synchronous SSL reads ignore socket timeouts);
// writes and the handshake stay synchronous - they always complete.
class WsClient {
  public:
    WsClient(const std::string &token, unsigned short port)
        : io_(), ctx_(ssl::context::tls_client) {
        ctx_.set_verify_mode(ssl::verify_none);
        stream_ = std::make_unique<websocket::stream<ssl::stream<tcp::socket>>>(
            io_, ctx_);
        tcp::resolver resolver{io_};
        const auto endpoints =
            resolver.resolve("127.0.0.1", std::to_string(port));
        asio::connect(stream_->next_layer().next_layer(), endpoints);
        // The TLS handshake is explicit even under the websocket stream.
        stream_->next_layer().handshake(ssl::stream_base::client);
        // Beast 1.92 carries extra handshake headers through the decorator
        // option, not through a handshake overload parameter.
        stream_->set_option(websocket::stream_base::decorator(
            [&token](http::request<http::empty_body> &request) -> void {
                request.set(http::field::authorization, "Bearer " + token);
            }));
        stream_->handshake("127.0.0.1", "/ws");
    }

    auto sendText(const std::string &wire) -> void {
        stream_->write(asio::buffer(wire));
    }

    // Reads one message; empty result = the peer closed the connection or
    // nothing arrived within `timeout`.
    auto receive(std::chrono::milliseconds timeout = std::chrono::milliseconds(
                     kReceiveTimeout)) -> std::string {
        beast::flat_buffer buffer;
        boost::system::error_code readError;
        bool timedOut = false;
        asio::steady_timer timer{io_};
        timer.expires_after(timeout);
        stream_->async_read(
            buffer,
            [&timer, &readError](boost::system::error_code errorCode,
                                 std::size_t) -> void {
                static_cast<void>(timer.cancel());
                readError = errorCode;
            });
        timer.async_wait(
            [&](const boost::system::error_code &errorCode) -> void {
                if (errorCode == asio::error::operation_aborted) {
                    return; // the read won the race
                }
                timedOut = true;
                // Abort the pending read so io_.run() can return; the stream
                // is dead afterwards, which is fine - the test already failed
                // its wait. beast 1.92 has no stream cancel(): aborting the
                // lowest layer aborts the whole read chain.
                boost::system::error_code ignored;
                // The lint matches the POSIX ::cancel by name; this asio
                // cancel returns nothing.
                // NOLINTNEXTLINE(bugprone-unused-return-value)
                stream_->next_layer().lowest_layer().cancel(ignored);
            });
        io_.run();
        io_.restart();
        if (readError || timedOut) {
            return "";
        }
        auto wire = beast::buffers_to_string(buffer.data());
        buffer.consume(buffer.size());
        return wire;
    }

    // The close code observed on the last read (0 when none).
    [[nodiscard]] auto closeCode() const -> int {
        return static_cast<int>(stream_->reason().code);
    }

    auto close(unsigned short code, const std::string &reason = "") -> void {
        boost::system::error_code ignored;
        stream_->close(websocket::close_reason(
                           static_cast<websocket::close_code>(code), reason),
                       ignored);
    }

  private:
    asio::io_context io_;
    ssl::context ctx_;
    std::unique_ptr<websocket::stream<ssl::stream<tcp::socket>>> stream_;
};

// Registers a user through the store directly and returns the device token
// (its only plaintext copy, like the register endpoint would print).
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
auto registerDeviceToken(server::Store &store, const std::string &user,
                         const std::string &token) -> void {
    const auto tokenHash = herald::sha256Hex(
        std::vector<std::uint8_t>(token.begin(), token.end()));
    static_cast<void>(store.registerDevice(user, tokenHash, kBaseMs));
}

// The full server stack: store, hub, sinks, listener with WS hooks and
// register/users routes, io_context on a helper thread.
class WsFixture {
  public:
    explicit WsFixture(const std::string &name,
                       server::Limits fixtureLimits = server::Limits{})
        : paths_(test_util::makeEphemeralCert(name)),
          dbPath_(freshWsDbPath(name)), limits_(fixtureLimits),
          store_(std::make_unique<server::Store>(
              dbPath_, []() -> std::string { return "TESTCODE"; },
              [this]() -> std::int64_t { return clock_.tick(); })),
          hub_([this]() -> std::int64_t { return clock_.tick(); }),
          messaging_(*store_, hub_,
                     [this]() -> std::int64_t { return clock_.tick(); }) {
        sslContext_.use_certificate_chain_file(paths_.first);
        sslContext_.use_private_key_file(paths_.second, ssl::context::pem);
        store_->migrate();

        // Reconnects push the undelivered backlog from the hub's attach
        // path (the production wiring, cli.cpp).
        hub_.setConnectHook([this](const std::string &user) -> void {
            messaging_.onConnect(user);
        });
        hooks_.authenticate = [this](const std::string &authorization)
            -> std::optional<server::Device> {
            server::HttpRequest request;
            request.authorization = authorization;
            return server::authenticateBearer(*store_, request);
        };
        hooks_.hub = &hub_;
        hooks_.callSink = &callSink_;
        hooks_.msgSink = &messaging_;
        hooks_.limits = limits_;
        hooks_.nowMs = [this]() -> std::int64_t { return clock_.tick(); };

        listener_ = std::make_unique<server::Listener>(io_, sslContext_,
                                                       router_, &hooks_);
        listener_->listen("127.0.0.1", 0);
        ioThread_ = std::thread([this]() -> void { io_.run(); });
    }

    ~WsFixture() {
        io_.stop();
        ioThread_.join();
    }
    WsFixture(const WsFixture &) = delete;
    auto operator=(const WsFixture &) -> WsFixture & = delete;

    [[nodiscard]] auto port() const -> unsigned short {
        return listener_->port();
    }
    [[nodiscard]] auto store() const -> server::Store & { return *store_; }
    [[nodiscard]] auto clock() -> FakeClock & { return clock_; }
    [[nodiscard]] auto dropCount() const -> int { return callSink_.drops; }
    [[nodiscard]] auto online(const std::string &user) const -> bool {
        return hub_.isOnline(user);
    }

  private:
    class CountingSink final : public server::ProtocolSink {
      public:
        std::atomic<int> drops{0};
        void onEnvelope(const std::string & /*fromUser*/,
                        const herald::Envelope & /*envelope*/,
                        std::int64_t /*deviceId*/) override {}
        void onSocketDrop(const std::string & /*user*/) override {
            drops.fetch_add(1, std::memory_order_relaxed);
        }
    };

    std::pair<std::string, std::string> paths_;
    std::string dbPath_;
    FakeClock clock_;
    server::Limits limits_;
    std::unique_ptr<server::Store> store_;
    server::Hub hub_;
    // io_ and sslContext_ precede the messaging sink's dependencies being
    CountingSink callSink_;
    // messaging_ references store_ and hub_, both declared above.
    server::Messaging messaging_;
    server::WsHooks hooks_;
    asio::io_context io_;
    ssl::context sslContext_{ssl::context::tls_server};
    server::Router router_;
    std::unique_ptr<server::Listener> listener_;
    std::thread ioThread_;
};

auto parseJson(const std::string &text) -> nlohmann::json {
    return nlohmann::json::parse(text, nullptr, false);
}

// The envelope "type" of a wire string; "" when unparseable.
auto wireType(const std::string &wire) -> std::string {
    const auto parsed = herald::parseEnvelope(wire);
    if (!parsed.envelope.has_value()) {
        return "";
    }
    return parsed.envelope->type;
}

// Log sink capture that a test thread may poll while the io thread emits
// lines: the sink lambda locks a mutex, so concurrent push/read is safe
// (no data race in the harness itself).
class LogCapture {
  public:
    LogCapture() {
        server::setLogSink([this](const std::string &line) -> void {
            const std::scoped_lock lock(mutex_);
            lines_.push_back(line);
        });
    }
    ~LogCapture() { server::setLogSink(nullptr); }
    LogCapture(const LogCapture &) = delete;
    auto operator=(const LogCapture &) -> LogCapture & = delete;

    // The "ws_closed" lines captured so far.
    auto closedLines() -> std::vector<std::string> {
        const std::scoped_lock lock(mutex_);
        std::vector<std::string> closed;
        for (const auto &line : lines_) {
            if (line.rfind("ws_closed ", 0) == 0) {
                closed.push_back(line);
            }
        }
        return closed;
    }

    // Polls until at least one ws_closed line shows up (the drop runs on
    // the io thread; the idle quantum bounds the wait).
    auto awaitClosedLine() -> std::vector<std::string> {
        for (int i = 0; i < kDropPollLimit; ++i) {
            auto closed = closedLines();
            if (!closed.empty()) {
                return closed;
            }
            std::this_thread::sleep_for(kDropPollQuantum);
        }
        return closedLines();
    }

  private:
    std::mutex mutex_;
    std::vector<std::string> lines_;
};

} // namespace

TEST(Ws, AuthAndPresenceBroadcast) {
    WsFixture fixture("presence");
    registerDeviceToken(fixture.store(), "anna", "token-anna");
    registerDeviceToken(fixture.store(), "eugene", "token-eugene");

    WsClient anna("token-anna", fixture.port());
    WsClient eugene("token-eugene", fixture.port());

    // Anna observes eugene coming online (and herself at attach time).
    bool sawSelfOnline = false;
    bool sawEugeneOnline = false;
    for (int i = 0; i < 4 && !sawEugeneOnline; ++i) {
        const auto wire = anna.receive();
        const auto parsed = parseJson(wire);
        if (parsed.is_discarded()) {
            continue;
        }
        const auto &body = parsed.at("body");
        if (parsed.at("type") == "presence.changed" &&
            body.value("user", "") == "anna" && body.value("online", false)) {
            sawSelfOnline = true;
        }
        if (parsed.at("type") == "presence.changed" &&
            body.value("user", "") == "eugene" && body.value("online", false)) {
            sawEugeneOnline = true;
        }
    }
    EXPECT_TRUE(sawSelfOnline);
    EXPECT_TRUE(sawEugeneOnline);
}

TEST(Ws, BadTokenRejected) {
    WsFixture fixture("bad-token");
    registerDeviceToken(fixture.store(), "anna", "token-anna");
    EXPECT_THROW((void)(WsClient("wrong-token", fixture.port())),
                 std::exception);
}

TEST(Ws, RevokedDeviceSocketClosed) {
    WsFixture fixture("revoked");
    registerDeviceToken(fixture.store(), "anna", "token-anna");
    WsClient anna("token-anna", fixture.port());
    static_cast<void>(anna.receive()); // own presence

    // Re-registration revokes the first device: its socket closes with 4001.
    registerDeviceToken(fixture.store(), "anna", "token-anna-2");
    WsClient anna2("token-anna-2", fixture.port());
    static_cast<void>(anna2.receive());

    static_cast<void>(anna.receive()); // the close frame: empty read
    EXPECT_EQ(anna.closeCode(), 4001);
}

TEST(Ws, PingGetsPong) {
    WsFixture fixture("ping");
    registerDeviceToken(fixture.store(), "anna", "token-anna");
    WsClient anna("token-anna", fixture.port());
    static_cast<void>(anna.receive());

    const auto ping = herald::Envelope{
        herald::kCurrentVersion,
        std::string(herald::kTypeSessionPing),
        "p1",
        kBaseMs,
        nlohmann::json::object(),
    };
    anna.sendText(herald::serialize(ping));
    const auto pong = anna.receive();
    EXPECT_EQ(wireType(pong), std::string(herald::kTypeSessionPong));
}

TEST(Ws, OversizedFrameCloses) {
    WsFixture fixture("oversize");
    registerDeviceToken(fixture.store(), "anna", "token-anna");
    WsClient anna("token-anna", fixture.port());
    static_cast<void>(anna.receive());

    const std::string oversized(herald::kMaxEnvelopeBytes + kOversizeExtraBytes,
                                'x');
    anna.sendText(oversized);
    static_cast<void>(anna.receive());
    EXPECT_EQ(anna.closeCode(), 1009);
}

TEST(Ws, RateLimitedConnectionClosed) {
    server::Limits limits;
    limits.envelopesPerMinute = 2;
    WsFixture fixture("rate", limits);
    registerDeviceToken(fixture.store(), "anna", "token-anna");
    WsClient anna("token-anna", fixture.port());
    static_cast<void>(anna.receive());

    const auto ping = herald::Envelope{
        herald::kCurrentVersion,
        std::string(herald::kTypeSessionPing),
        "p",
        kBaseMs,
        nlohmann::json::object(),
    };
    anna.sendText(herald::serialize(ping));
    anna.sendText(herald::serialize(ping));
    anna.sendText(herald::serialize(ping)); // over the budget of 2

    // Two pongs, then the rate_limited error, then the server closes 4002.
    bool sawRateLimited = false;
    for (int i = 0; i < 4 && !sawRateLimited; ++i) {
        const auto wire = anna.receive();
        if (wireType(wire) == std::string(herald::kTypeSessionError)) {
            const auto parsed = parseJson(wire);
            EXPECT_EQ(parsed.at("body").value("code", ""), "rate_limited");
            sawRateLimited = true;
        }
    }
    EXPECT_TRUE(sawRateLimited);
    static_cast<void>(anna.receive()); // the close frame
    EXPECT_EQ(anna.closeCode(), 4002);
}

TEST(Ws, IdleConnectionClosed) {
    server::Limits limits;
    limits.idleTimeoutSec = static_cast<int>(kIdleTimeoutSec);
    WsFixture fixture("idle", limits);
    registerDeviceToken(fixture.store(), "anna", "token-anna");
    WsClient anna("token-anna", fixture.port());
    static_cast<void>(anna.receive());

    // Moving the injected clock past the idle deadline makes the session's
    // next 100 ms idle check close the connection - no sleeps in the test.
    fixture.clock().advance(kIdleAdvanceMs);
    const auto idleError = anna.receive();
    EXPECT_EQ(wireType(idleError), std::string(herald::kTypeSessionError));
    static_cast<void>(anna.receive()); // the close frame
    EXPECT_EQ(anna.closeCode(), 1000);
}

TEST(Ws, UnsupportedVersionGetsErrorAndClose) {
    WsFixture fixture("version");
    registerDeviceToken(fixture.store(), "anna", "token-anna");
    WsClient anna("token-anna", fixture.port());
    static_cast<void>(anna.receive());

    const auto versionTwo = herald::Envelope{
        2,
        std::string(herald::kTypeSessionPing),
        "v2",
        kBaseMs,
        nlohmann::json::object(),
    };
    anna.sendText(herald::serialize(versionTwo));
    const auto error = anna.receive();
    EXPECT_EQ(wireType(error), std::string(herald::kTypeSessionError));
    const auto parsed = parseJson(error);
    EXPECT_EQ(parsed.at("body").value("code", ""), "unsupported_version");
    static_cast<void>(anna.receive());
    EXPECT_EQ(anna.closeCode(), 1000);
}

TEST(Ws, MalformedEnvelopeAnsweredWithError) {
    WsFixture fixture("malformed-ws");
    registerDeviceToken(fixture.store(), "anna", "token-anna");
    WsClient anna("token-anna", fixture.port());
    static_cast<void>(anna.receive());

    anna.sendText("not json at all");
    const auto error = anna.receive();
    EXPECT_EQ(wireType(error), std::string(herald::kTypeSessionError));
    const auto parsed = parseJson(error);
    EXPECT_EQ(parsed.at("body").value("code", ""), "invalid_envelope");
    // The connection stays open: a follow-up ping still gets a pong.
    const auto ping = herald::Envelope{
        herald::kCurrentVersion,
        std::string(herald::kTypeSessionPing),
        "p",
        kBaseMs,
        nlohmann::json::object(),
    };
    anna.sendText(herald::serialize(ping));
    EXPECT_EQ(wireType(anna.receive()), std::string(herald::kTypeSessionPong));
}

TEST(Ws, HelloMismatchCloses) {
    WsFixture fixture("hello");
    registerDeviceToken(fixture.store(), "anna", "token-anna");
    WsClient anna("token-anna", fixture.port());
    static_cast<void>(anna.receive());

    const auto hello = herald::Envelope{
        herald::kCurrentVersion,
        std::string(herald::kTypeSessionHello),
        "h",
        kBaseMs,
        herald::SessionHello{"bob", "device"}.toBody(),
    };
    anna.sendText(herald::serialize(hello));
    const auto error = anna.receive();
    const auto parsed = parseJson(error);
    EXPECT_EQ(parsed.at("body").value("code", ""), "hello_mismatch");
    static_cast<void>(anna.receive());
    EXPECT_EQ(anna.closeCode(), 4003);
}

TEST(Ws, ClientPresenceIgnored) {
    WsFixture fixture("presence-ignore");
    registerDeviceToken(fixture.store(), "anna", "token-anna");
    WsClient anna("token-anna", fixture.port());
    static_cast<void>(anna.receive());

    const auto presence = herald::Envelope{
        herald::kCurrentVersion,
        std::string(herald::kTypePresenceChanged),
        "pr",
        kBaseMs,
        herald::PresenceChanged{"bob", true}.toBody(),
    };
    anna.sendText(herald::serialize(presence));
    // Ignored: the next ping is answered normally.
    const auto ping = herald::Envelope{
        herald::kCurrentVersion,
        std::string(herald::kTypeSessionPing),
        "p",
        kBaseMs,
        nlohmann::json::object(),
    };
    anna.sendText(herald::serialize(ping));
    EXPECT_EQ(wireType(anna.receive()), std::string(herald::kTypeSessionPong));
}

TEST(Ws, SocketDropNotifiesSink) {
    WsFixture fixture("drop");
    registerDeviceToken(fixture.store(), "anna", "token-anna");
    {
        WsClient anna("token-anna", fixture.port());
        static_cast<void>(anna.receive());
        anna.close(server::kWsCloseNormal);
    }
    // The drop path runs on the io thread; the idle quantum bounds the wait.
    int attempts = 0;
    while (fixture.dropCount() == 0 && attempts < kDropPollLimit) {
        std::this_thread::sleep_for(kDropPollQuantum);
        ++attempts;
    }
    EXPECT_GT(fixture.dropCount(), 0);
}

// Every session end must log one ws_closed line with the close codes and
// reasons the server sent and received, and how the handshake ended.
TEST(Ws, CloseCodesLoggedOnServerInitiatedHandshake) {
    WsFixture fixture("log-close");
    registerDeviceToken(fixture.store(), "anna", "token-anna");
    WsClient anna("token-anna", fixture.port());
    static_cast<void>(anna.receive());

    LogCapture capture;
    const auto hello = herald::Envelope{
        herald::kCurrentVersion,
        std::string(herald::kTypeSessionHello),
        "h",
        kBaseMs,
        herald::SessionHello{"bob", "device"}.toBody(),
    };
    anna.sendText(herald::serialize(hello));
    static_cast<void>(anna.receive()); // the hello_mismatch error
    // Send the client's own close frame without reading the server's: a
    // client that already consumed the peer's close frame sends no echo
    // (beast goes straight to teardown), while this one completes the
    // handshake with its own code and reason.
    anna.close(server::kWsCloseNormal, "token-anna private message");

    const auto closed = capture.awaitClosedLine();
    ASSERT_EQ(closed.size(), 1U) << "one log line per session end";
    EXPECT_NE(closed.front().find("user=anna"), std::string::npos)
        << closed.front();
    EXPECT_NE(closed.front().find("sent=4003"), std::string::npos)
        << closed.front();
    EXPECT_NE(closed.front().find("recv=1000"), std::string::npos)
        << closed.front();
    EXPECT_EQ(closed.front().find("token-anna"), std::string::npos);
    EXPECT_EQ(closed.front().find("private message"), std::string::npos);
    EXPECT_NE(closed.front().find("end=completed"), std::string::npos)
        << closed.front();
}

TEST(Ws, CloseCodesLoggedOnAbruptDrop) {
    WsFixture fixture("log-drop");
    registerDeviceToken(fixture.store(), "anna", "token-anna");
    LogCapture capture;
    {
        WsClient anna("token-anna", fixture.port());
        static_cast<void>(anna.receive());
        // Destroying the client tears the socket down: no close frames
        // travel in either direction.
    }

    const auto closed = capture.awaitClosedLine();
    ASSERT_EQ(closed.size(), 1U) << "one log line per session end";
    EXPECT_NE(closed.front().find("user=anna"), std::string::npos)
        << closed.front();
    EXPECT_NE(closed.front().find("sent=-/-"), std::string::npos)
        << closed.front();
    EXPECT_NE(closed.front().find("recv=-/-"), std::string::npos)
        << closed.front();
    EXPECT_NE(closed.front().find("end=dropped"), std::string::npos)
        << closed.front();
}

// A peer that never answers the server's close frame must not hold the
// closing session as the user's live socket: the handshake is bounded by
// kWsCloseHandshakeTimeoutMs on the injected clock, after which the
// session is dropped (drop() is idempotent) and the socket closed.
TEST(Ws, CloseHandshakeDeadlineDropsSilentPeer) {
    // Default limits: the close deadline must fire well before the 300 s
    // idle timeout could ever contribute.
    WsFixture fixture("close-deadline");
    registerDeviceToken(fixture.store(), "anna", "token-anna");
    WsClient anna("token-anna", fixture.port());
    static_cast<void>(anna.receive());

    const auto hello = herald::Envelope{
        herald::kCurrentVersion,
        std::string(herald::kTypeSessionHello),
        "h",
        kBaseMs,
        herald::SessionHello{"bob", "device"}.toBody(),
    };
    anna.sendText(herald::serialize(hello));
    static_cast<void>(anna.receive()); // the hello_mismatch error
    // The server's close frame stays unread: this peer never answers it.

    // Before the deadline the session stays registered.
    EXPECT_TRUE(fixture.online("anna"));

    fixture.clock().advance(kSecondMs + server::kWsCloseHandshakeTimeoutMs);

    // The next idle tick past the deadline drops the session; the idle
    // quantum bounds the wait.
    int attempts = 0;
    while (fixture.dropCount() == 0 && attempts < kDropPollLimit) {
        std::this_thread::sleep_for(kDropPollQuantum);
        ++attempts;
    }
    EXPECT_GT(fixture.dropCount(), 0);
    EXPECT_FALSE(fixture.online("anna"));
    // The socket is closed as well: the ignoring client's bounded read
    // ends instead of hanging.
    EXPECT_EQ(anna.receive(), "");
}

// Seeds one stored message from bob to anna and returns quietly.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
auto seedMessage(server::Store &store, const std::string &msgId,
                 std::int64_t tsMs) -> void {
    static_cast<void>(store.storeMessage(
        {msgId, "bob", "anna", "hello", std::nullopt, 0, tsMs}));
}

// A session envelope with a fresh id (only the test thread sends, so a
// counter is enough).
auto envelope(std::string_view type, nlohmann::json body) -> herald::Envelope {
    static int nextId = 0;
    return {
        herald::kCurrentVersion,
        std::string(type),
        "e" + std::to_string(++nextId),
        kBaseMs,
        std::move(body),
    };
}

// One msg.ack-* envelope at watermark `uptoSeq`.
auto ackEnvelope(std::string_view type, std::int64_t uptoSeq,
                 const std::string &conversation) -> herald::Envelope {
    return envelope(type, herald::MsgAck{conversation, uptoSeq}.toBody());
}

// The "code" of a session.error wire string; "" for anything else.
auto errorCode(const std::string &wire) -> std::string {
    const auto parsed = parseJson(wire);
    if (!parsed.is_object() ||
        parsed.value("type", "") != herald::kTypeSessionError) {
        return "";
    }
    return parsed.value("body", nlohmann::json::object()).value("code", "");
}

// Sends one session.ping and expects the pong: the proof that the session
// is still open and has handled everything sent before the ping. The
// deadline defaults to the plain receive guard; callers whose pong waits
// behind a backlog the server must drain first pass a larger budget.
auto expectPong(WsClient &client,
                std::chrono::milliseconds pongTimeout =
                    std::chrono::milliseconds(kReceiveTimeout)) -> void {
    client.sendText(herald::serialize(
        envelope(herald::kTypeSessionPing, nlohmann::json::object())));
    EXPECT_EQ(wireType(client.receive(pongTimeout)),
              std::string(herald::kTypeSessionPong));
}

// The over-budget ending: one session.error{rate_limited}, then the
// server's 4002 close.
auto expectRateLimitedClose(WsClient &client) -> void {
    EXPECT_EQ(errorCode(client.receive()), "rate_limited");
    static_cast<void>(client.receive()); // the close frame
    EXPECT_EQ(client.closeCode(), 4002);
}

// Sends `count` msg.ack-read envelopes at rising watermarks.
auto sendReadAcks(WsClient &client, const std::string &conversation, int count)
    -> void {
    for (int i = 0; i < count; ++i) {
        client.sendText(herald::serialize(
            ackEnvelope(herald::kTypeMsgAckRead, i + 1, conversation)));
    }
}

// A post-offline replay above the shared budget, answered the way the real
// client does with the conversation open on screen (MessagingService's
// handleDeliver plus the view model's read-on-delivery): one
// msg.ack-delivered AND one msg.ack-read per delivered message, two
// receipts for one msg.deliver. `readFirst` picks the order inside every
// pair. That burst is legitimate traffic and must not trip any budget.
auto expectBacklogAckStormNotRateLimited(const std::string &name,
                                         bool readFirst) -> void {
    WsFixture fixture(name); // default limits: 600 envelopes/min
    registerDeviceToken(fixture.store(), "anna", "token-anna");
    registerDeviceToken(fixture.store(), "bob", "token-bob");
    const auto conv = server::conversationKey("anna", "bob");
    for (int i = 0; i < kAckStormMessages; ++i) {
        seedMessage(fixture.store(), "storm-" + std::to_string(i), kBaseMs + i);
    }

    WsClient anna("token-anna", fixture.port());
    static_cast<void>(anna.receive()); // own presence
    for (int i = 0; i < kAckStormMessages; ++i) {
        static_cast<void>(anna.receive()); // the msg.deliver backlog
    }

    for (int i = 0; i < kAckStormMessages; ++i) {
        const auto seq = i + 1;
        const auto delivered = herald::serialize(
            ackEnvelope(herald::kTypeMsgAckDelivered, seq, conv));
        const auto read =
            herald::serialize(ackEnvelope(herald::kTypeMsgAckRead, seq, conv));
        anna.sendText(readFirst ? read : delivered);
        anna.sendText(readFirst ? delivered : read);
    }
    // The session must still be open: a ping is answered with a pong. The
    // pong waits behind the storm's drain, so it gets the storm-scaled
    // budget (see kStormPongTimeout), not the plain guard.
    expectPong(anna, kStormPongTimeout);
}

TEST(Ws, AckStormFromBacklogIsNotRateLimited) {
    expectBacklogAckStormNotRateLimited("ack-storm", false);
}

// The same replay with the read receipt first inside every pair.
TEST(Ws, AckStormReadBeforeDeliveredIsNotRateLimited) {
    expectBacklogAckStormNotRateLimited("ack-storm-read-first", true);
}

// The client answers an opened conversation that already holds messages
// with one msg.ack-read (MessagingService.open). Nothing was delivered to
// this session behind it, so the receipt has no grant: it is still
// processed - the read watermark moves - and the session stays open.
TEST(Ws, AckReadOnOpenWithoutDeliveriesStaysOpen) {
    WsFixture fixture("ack-read-on-open"); // default limits: 600 envelopes/min
    registerDeviceToken(fixture.store(), "anna", "token-anna");
    registerDeviceToken(fixture.store(), "bob", "token-bob");
    const auto conv = server::conversationKey("anna", "bob");
    // A message bob sent in an earlier session of anna's: it was delivered
    // then (her delivered watermark covers it), so her connect hook pushes
    // nothing, and it is unread to this day.
    seedMessage(fixture.store(), "open-1", kBaseMs);
    fixture.store().advanceReceipts(conv, "anna", "bob", 1, 0);

    WsClient anna("token-anna", fixture.port());
    static_cast<void>(anna.receive()); // own presence

    anna.sendText(
        herald::serialize(ackEnvelope(herald::kTypeMsgAckRead, 1, conv)));
    expectPong(anna);
    EXPECT_EQ(fixture.store().receiptsOf(conv, "anna", "bob").second, 1);
}

// Receipts with no grant behind them - the ack-read of a conversation
// reopened, a duplicate or a stale ack - are admitted through the session's
// own window of limits.envelopesPerMinute ungranted receipts per 60 s,
// apart from the shared window: inside it they are processed and the
// session stays open, the first receipt beyond it is told and closed 4002.
TEST(Ws, UngrantedAckFloodCloses4002) {
    server::Limits limits;
    limits.envelopesPerMinute = kTinyBudget;
    WsFixture fixture("ack-no-grant", limits);
    registerDeviceToken(fixture.store(), "anna", "token-anna");
    const auto conv = server::conversationKey("anna", "bob");
    WsClient anna("token-anna", fixture.port());
    static_cast<void>(anna.receive()); // own presence

    // The two windows are apart: two pings already sit in the shared one,
    // a full ungranted window still fits, and so does the ping after it.
    expectPong(anna);
    expectPong(anna);
    sendReadAcks(anna, conv, kTinyBudget);
    expectPong(anna);

    // Entries expire after 60 s, by the shared window's rule: a fresh
    // ungranted window.
    fixture.clock().advance(kRateWindowMs);
    sendReadAcks(anna, conv, kTinyBudget);
    expectPong(anna);

    // Beyond the window: told and closed.
    sendReadAcks(anna, conv, 1);
    expectRateLimitedClose(anna);
}

// The same with real deliveries: every msg.deliver grants both receipts
// the client answers it with (delivered and read), so twice the delivered
// count is covered by grants. Only then does the ungranted window apply,
// and the first receipt beyond it closes the session.
TEST(Ws, AckFloodBeyondGrantsCloses4002) {
    server::Limits limits;
    limits.envelopesPerMinute = kTinyBudget;
    WsFixture fixture("ack-over", limits);
    registerDeviceToken(fixture.store(), "anna", "token-anna");
    registerDeviceToken(fixture.store(), "bob", "token-bob");
    const auto conv = server::conversationKey("anna", "bob");
    for (int i = 0; i < kDeliveredMessages; ++i) {
        seedMessage(fixture.store(), "over-" + std::to_string(i), kBaseMs + i);
    }

    WsClient anna("token-anna", fixture.port());
    static_cast<void>(anna.receive()); // own presence
    for (int i = 0; i < kDeliveredMessages; ++i) {
        static_cast<void>(anna.receive()); // the msg.deliver backlog
    }

    // The client's answer to every delivered message: delivered, then read.
    for (int i = 0; i < kDeliveredMessages; ++i) {
        anna.sendText(herald::serialize(
            ackEnvelope(herald::kTypeMsgAckDelivered, i + 1, conv)));
        anna.sendText(herald::serialize(
            ackEnvelope(herald::kTypeMsgAckRead, i + 1, conv)));
    }
    expectPong(anna);

    // The grants are spent: further receipts ride the ungranted window.
    sendReadAcks(anna, conv, kTinyBudget);
    expectPong(anna);

    // Beyond it: told and closed.
    sendReadAcks(anna, conv, 1);
    expectRateLimitedClose(anna);
}

// Pin: the shared budget still applies to non-ack envelopes - here
// msg.sync - even though acks are exempt from it.
TEST(Ws, MessageFloodStillCloses4002) {
    server::Limits limits;
    limits.envelopesPerMinute = 2;
    WsFixture fixture("msg-flood", limits);
    registerDeviceToken(fixture.store(), "anna", "token-anna");
    WsClient anna("token-anna", fixture.port());
    static_cast<void>(anna.receive());

    const auto sync = herald::Envelope{
        herald::kCurrentVersion,
        std::string(herald::kTypeMsgSync),
        "s",
        kBaseMs,
        herald::MsgSync{server::conversationKey("anna", "bob"), 0}.toBody(),
    };
    anna.sendText(herald::serialize(sync));
    anna.sendText(herald::serialize(sync));
    anna.sendText(herald::serialize(sync)); // over the budget of 2

    bool sawRateLimited = false;
    for (int i = 0; i < 4 && !sawRateLimited; ++i) {
        const auto wire = anna.receive();
        if (wireType(wire) == std::string(herald::kTypeSessionError)) {
            const auto parsed = parseJson(wire);
            EXPECT_EQ(parsed.at("body").value("code", ""), "rate_limited");
            sawRateLimited = true;
        }
    }
    EXPECT_TRUE(sawRateLimited);
    static_cast<void>(anna.receive()); // the close frame
    EXPECT_EQ(anna.closeCode(), 4002);
}

TEST(Ws, IdleCloseHandshakeDeadlineDropsSilentPeer) {
    server::Limits limits;
    limits.idleTimeoutSec = static_cast<int>(kIdleTimeoutSec);
    WsFixture fixture("idle-close-deadline", limits);
    registerDeviceToken(fixture.store(), "anna", "token-anna");
    WsClient anna("token-anna", fixture.port());
    static_cast<void>(anna.receive());

    fixture.clock().advance(kIdleAdvanceMs);
    EXPECT_EQ(wireType(anna.receive()), std::string(herald::kTypeSessionError));
    // The error write can reach the client before close() records its
    // deadline on the io thread. Advance while polling to cover that race.
    int attempts = 0;
    while (fixture.dropCount() == 0 && attempts < kDropPollLimit) {
        fixture.clock().advance(kSecondMs + server::kWsCloseHandshakeTimeoutMs);
        std::this_thread::sleep_for(kDropPollQuantum);
        ++attempts;
    }
    EXPECT_GT(fixture.dropCount(), 0);
    EXPECT_FALSE(fixture.online("anna"));
}
