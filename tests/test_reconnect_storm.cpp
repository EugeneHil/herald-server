// Reconnect-storm regression test: WebSocket connect/disconnect churn from
// several concurrent clients while a burst of GET /api/v1/users and
// GET /api/v1/turn requests is in flight, against the in-process listener
// test_ws.cpp and test_http.cpp drive (real TLS + WebSocket upgrade on an
// ephemeral port, the io_context on one helper thread - the production
// threading model, where ioContext.run() has a single thread).
//
// Every wait below is a bounded condition poll; every blocking client
// operation carries a socket receive timeout, so a server that stops
// answering fails the test instead of hanging it.
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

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
// The fixture's per-connection envelope budget: one ping over it makes the
// server close the connection with 4002.
constexpr int kRateBudget = 2;
constexpr int kHttpVersion11 = 11;
constexpr int kStatusOk = 200;
// Bounds: how long a condition may take to settle (3 s at the 10 ms
// quantum), how long one blocking client read may take, and the size of
// the storm.
constexpr int kSettlePollLimit = 300;
constexpr auto kPollQuantum = std::chrono::milliseconds(10);
constexpr auto kReceiveTimeout = std::chrono::seconds(5);
constexpr std::size_t kWsClients = 3;
constexpr int kCyclesPerClient = 8;
constexpr std::size_t kHttpThreads = 2;
constexpr int kHttpRequestsPerThread = 24;
// The three ways a client leaves: the server closes it (envelope budget
// exceeded), the app is killed (socket dropped without a close frame), and
// a well-behaved close handshake.
constexpr int kDepartures = 3;
constexpr int kDepartServerClose = 0;
constexpr int kDepartAbruptDrop = 1;
constexpr int kDepartGracefulClose = 2;
constexpr int kMaxDrainReads = 8;

// The database path for a test, with any previous files removed first (the
// fixture's Store must open a fresh file; deleting it after opening would
// break the connection).
auto freshStormDbPath(const std::string &name) -> std::string {
    const auto dbPath =
        std::string(::testing::TempDir()) + "herald-storm-" + name + ".db";
    for (const auto *const suffix : {"", "-wal", "-shm"}) {
        std::error_code ignored;
        std::filesystem::remove(dbPath + suffix, ignored);
    }
    return dbPath;
}

// Bounds every blocking read on `socket`: without a receive timeout, a
// server that stops answering would hang the test instead of failing it.
// The option takes a timeval on POSIX and a millisecond count (a DWORD,
// which is an unsigned long) on Windows.
auto boundReceives(tcp::socket &socket) -> void {
#ifdef _WIN32
    const auto timeout = static_cast<unsigned long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(kReceiveTimeout)
            .count());
    static_cast<void>(::setsockopt(socket.native_handle(), SOL_SOCKET,
                                   SO_RCVTIMEO,
                                   reinterpret_cast<const char *>(&timeout),
                                   static_cast<int>(sizeof(timeout))));
#else
    timeval timeout{};
    timeout.tv_sec = static_cast<time_t>(kReceiveTimeout.count());
    static_cast<void>(::setsockopt(socket.native_handle(), SOL_SOCKET,
                                   SO_RCVTIMEO, &timeout,
                                   static_cast<int>(sizeof(timeout))));
#endif
}

// A sync WebSocket client over TLS with a bearer token; the constructor
// performs the TCP connect, the TLS handshake and the WebSocket upgrade.
// Sync SSL calls need no io_context.run(). The receive timeout turns a
// server that never answers into a failed read.
class StormClient {
  public:
    StormClient(const std::string &token, unsigned short port)
        : io_(), ctx_(ssl::context::tls_client) {
        ctx_.set_verify_mode(ssl::verify_none);
        stream_ = std::make_unique<websocket::stream<ssl::stream<tcp::socket>>>(
            io_, ctx_);
        tcp::resolver resolver{io_};
        const auto endpoints =
            resolver.resolve("127.0.0.1", std::to_string(port));
        asio::connect(stream_->next_layer().next_layer(), endpoints);
        boundReceives(stream_->next_layer().next_layer());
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
        static_cast<void>(stream_->write(asio::buffer(wire)));
    }

    // Reads one message; an empty result means the peer closed the
    // connection or the read timed out.
    auto receive() -> std::string {
        beast::flat_buffer buffer;
        boost::system::error_code errorCode;
        stream_->read(buffer, errorCode);
        if (errorCode) {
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

    // A well-behaved client: sends a close frame and waits for the server
    // to end the connection. (The app being killed is the destructor: the
    // socket goes away without a close frame.)
    auto closeGracefully() -> void {
        boost::system::error_code ignored;
        stream_->close(websocket::close_reason(server::kWsCloseNormal),
                       ignored);
    }

  private:
    asio::io_context io_;
    ssl::context ctx_;
    std::unique_ptr<websocket::stream<ssl::stream<tcp::socket>>> stream_;
};

// One HTTPS GET against 127.0.0.1:port (a fresh TLS connection per request,
// like the apps' URL sessions). Certificate verification is off (the server
// presents an ephemeral self-signed certificate).
auto httpsGet(const std::string &host, unsigned short port,
              // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
              const std::string &target, const std::string &authorization)
    -> std::pair<int, std::string> {
    asio::io_context clientIo;
    ssl::context clientContext{ssl::context::tls_client};
    clientContext.set_verify_mode(ssl::verify_none);
    ssl::stream<tcp::socket> stream{clientIo, clientContext};

    tcp::resolver resolver{clientIo};
    const auto endpoints = resolver.resolve(host, std::to_string(port));
    asio::connect(stream.next_layer(), endpoints);
    boundReceives(stream.next_layer());
    stream.handshake(ssl::stream_base::client);

    http::request<http::string_body> request{http::verb::get, target,
                                             kHttpVersion11};
    request.set(http::field::authorization, authorization);
    request.prepare_payload();
    http::write(stream, request);

    beast::flat_buffer buffer;
    http::response<http::string_body> response;
    boost::system::error_code errorCode;
    http::read(stream, buffer, response, errorCode);
    if (errorCode) {
        return {0, errorCode.message()};
    }
    return {static_cast<int>(response.result_int()), response.body()};
}

// The "type" of a wire envelope; "" when it is not a parseable envelope.
auto wireType(const std::string &wire) -> std::string {
    const auto parsed = herald::parseEnvelope(wire);
    if (!parsed.envelope.has_value()) {
        return "";
    }
    return parsed.envelope->type;
}

// The session.ping envelope with the id `pingId`.
auto pingWire(const std::string &pingId) -> std::string {
    const auto ping = herald::Envelope{
        herald::kCurrentVersion,
        std::string(herald::kTypeSessionPing),
        pingId,
        kBaseMs,
        nlohmann::json::object(),
    };
    return herald::serialize(ping);
}

// What one worker thread saw; `error` is the first failure (empty when the
// worker ran clean).
struct WorkerReport {
    std::string error;
};

// The full server stack: store, hub, sinks, users/turn routes, the listener
// with WS hooks, io_context on a helper thread. The hub counts every attach
// (through its connect hook) and the call sink every socket drop, so a test
// can check the conservation law: every attached session reports exactly
// one drop.
class StormFixture {
  public:
    StormFixture(const std::string &name, const server::Limits &limits)
        : paths_(test_util::makeEphemeralCert(name)),
          dbPath_(freshStormDbPath(name)),
          store_(std::make_unique<server::Store>(
              dbPath_, []() -> std::string { return "TESTCODE"; },
              []() -> std::int64_t { return kBaseMs; })),
          hub_([]() -> std::int64_t { return kBaseMs; }) {
        sslContext_.use_certificate_chain_file(paths_.first);
        sslContext_.use_private_key_file(paths_.second, ssl::context::pem);
        store_->migrate();
        config_.turnSecret = "storm-secret";

        hub_.setConnectHook([this](const std::string & /*user*/) -> void {
            attachCount_.fetch_add(1, std::memory_order_relaxed);
        });
        hooks_.authenticate = [this](const std::string &authorization)
            -> std::optional<server::Device> {
            server::HttpRequest request;
            request.authorization = authorization;
            return server::authenticateBearer(*store_, request);
        };
        hooks_.hub = &hub_;
        hooks_.callSink = &callSink_;
        hooks_.msgSink = &msgSink_;
        hooks_.limits = limits;
        hooks_.nowMs = []() -> std::int64_t { return kBaseMs; };

        router_.add(
            "GET", "/api/v1/users",
            [this](const server::HttpRequest &request) -> server::HttpResponse {
                return server::handleUsers(*store_, request);
            });
        router_.add(
            "GET", "/api/v1/turn",
            [this](const server::HttpRequest &request) -> server::HttpResponse {
                return server::handleTurn(config_, *store_, request);
            });
        listener_ = std::make_unique<server::Listener>(io_, sslContext_,
                                                       router_, &hooks_);
        listener_->listen("127.0.0.1", 0);
        // The storm's request lines would only bury real failures.
        server::setLogSink([](const std::string & /*line*/) -> void {});
        ioThread_ = std::thread([this]() -> void { io_.run(); });
    }

    ~StormFixture() {
        io_.stop();
        ioThread_.join();
        server::setLogSink(nullptr);
    }
    StormFixture(const StormFixture &) = delete;
    auto operator=(const StormFixture &) -> StormFixture & = delete;

    [[nodiscard]] auto port() const -> unsigned short {
        return listener_->port();
    }
    [[nodiscard]] auto store() const -> server::Store & { return *store_; }

    // Registers a user through the store directly (the register endpoint's
    // device row) under a token the tests choose.
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
    static void seedUser(server::Store &store, const std::string &user,
                         const std::string &token) {
        const auto tokenHash = herald::sha256Hex(
            std::vector<std::uint8_t>(token.begin(), token.end()));
        static_cast<void>(store.registerDevice(user, tokenHash, kBaseMs));
    }

    [[nodiscard]] auto attachCount() const -> int {
        return attachCount_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] auto dropCount() const -> int {
        return callSink_.drops.load(std::memory_order_relaxed);
    }
    [[nodiscard]] auto onlineUsers() const -> std::vector<std::string> {
        return hub_.onlineUsers();
    }

    // Polls until nobody is registered as online and every attached session
    // has reported its drop; false when the bound runs out (a session that
    // never reports its drop stays registered).
    [[nodiscard]] auto waitUntilSettled() -> bool {
        const auto settled = [this]() -> bool {
            return hub_.onlineUsers().empty() && dropCount() == attachCount();
        };
        for (int attempt = 0; attempt < kSettlePollLimit; ++attempt) {
            if (settled()) {
                return true;
            }
            std::this_thread::sleep_for(kPollQuantum);
        }
        return settled();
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
    std::unique_ptr<server::Store> store_;
    server::Hub hub_;
    CountingSink callSink_;
    server::NullSink msgSink_;
    server::Config config_;
    std::atomic<int> attachCount_{0};
    server::WsHooks hooks_;
    asio::io_context io_;
    ssl::context sslContext_{ssl::context::tls_server};
    server::Router router_;
    std::unique_ptr<server::Listener> listener_;
    std::thread ioThread_;
};

// One connection's life for a churn client: connect, read the own-presence
// broadcast, then leave the way `departure` says. Returns the first failure
// (empty when the server behaved as the protocol promises).
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
auto runCycle(const std::string &token, unsigned short port, int departure)
    -> std::string {
    try {
        StormClient client(token, port);
        if (client.receive().empty()) {
            return "no presence broadcast after the upgrade";
        }
        if (departure == kDepartGracefulClose) {
            client.closeGracefully();
            return "";
        }
        if (departure == kDepartAbruptDrop) {
            return ""; // the client going out of scope is the app killed
        }
        // Over the envelope budget: the server answers the budget's worth
        // of pongs, then session.error{rate_limited} and a close frame.
        for (int ping = 0; ping <= kRateBudget; ++ping) {
            client.sendText(pingWire("p" + std::to_string(ping)));
        }
        bool sawRateLimited = false;
        bool sawClose = false;
        for (int read = 0; read < kMaxDrainReads && !sawClose; ++read) {
            const auto wire = client.receive();
            // The close frame ends the connection: an empty read that
            // leaves the close code on the stream.
            sawClose = wire.empty();
            if (wireType(wire) == std::string(herald::kTypeSessionError)) {
                const auto parsed = nlohmann::json::parse(wire, nullptr, false);
                sawRateLimited =
                    parsed.at("body").value("code", "") == "rate_limited";
            }
        }
        if (!sawRateLimited) {
            return "the server did not answer an over-budget ping with "
                   "session.error{rate_limited}";
        }
        if (!sawClose || client.closeCode() != server::kWsCloseRateLimited) {
            return "expected close 4002, saw " +
                   std::to_string(client.closeCode());
        }
        return "";
    } catch (const std::exception &error) {
        return error.what();
    }
}

// The churn worker: kCyclesPerClient connections leaving a different way
// each time, the last one closed by the server.
auto runChurn(const std::string &token, unsigned short port) -> WorkerReport {
    WorkerReport report;
    for (int cycle = 0; cycle < kCyclesPerClient; ++cycle) {
        // The last connection is the server-closed one, so its session is
        // the one the hub keeps for this user once the storm is over.
        const int departure = cycle + 1 == kCyclesPerClient
                                  ? kDepartServerClose
                                  : cycle % kDepartures;
        report.error = runCycle(token, port, departure);
        if (!report.error.empty()) {
            return report;
        }
    }
    return report;
}

// The HTTP burst worker: alternating GET /api/v1/users and GET /api/v1/turn
// on fresh connections while the churn runs.
auto runHttpBurst(const std::string &token, unsigned short port)
    -> WorkerReport {
    WorkerReport report;
    for (int request = 0; request < kHttpRequestsPerThread; ++request) {
        const std::string target =
            request % 2 == 0 ? "/api/v1/users?prefix=storm" : "/api/v1/turn";
        const auto [status, body] =
            httpsGet("127.0.0.1", port, target, "Bearer " + token);
        if (status != kStatusOk) {
            report.error = target;
            report.error += " answered ";
            report.error += std::to_string(status);
            report.error += ' ';
            report.error += body;
            return report;
        }
    }
    return report;
}

// What the storm's workers reported.
struct StormReports {
    std::array<WorkerReport, kWsClients> churn{};
    std::array<WorkerReport, kHttpThreads> http{};
};

// Runs the storm: every user churns through kCyclesPerClient connections on
// its own thread while kHttpThreads request bursts run alongside.
auto runStorm(const std::array<std::string, kWsClients> &users,
              const StormFixture &fixture) -> StormReports {
    StormReports reports;
    std::vector<std::thread> workers;
    workers.reserve(users.size() + kHttpThreads);
    for (std::size_t index = 0; index < users.size(); ++index) {
        workers.emplace_back([&reports, &users, index, &fixture]() -> void {
            reports.churn[index] =
                runChurn("token-" + users[index], fixture.port());
        });
    }
    for (std::size_t index = 0; index < kHttpThreads; ++index) {
        workers.emplace_back([&reports, &users, index, &fixture]() -> void {
            reports.http[index] = runHttpBurst(
                "token-" + users[index % users.size()], fixture.port());
        });
    }
    for (auto &worker : workers) {
        worker.join();
    }
    return reports;
}

// The first failure any worker reported, naming the churn user it belongs
// to; empty when every worker ran clean.
auto firstFailure(const std::array<std::string, kWsClients> &users,
                  const StormReports &reports) -> std::string {
    for (std::size_t index = 0; index < users.size(); ++index) {
        if (!reports.churn[index].error.empty()) {
            return users[index] + ": " + reports.churn[index].error;
        }
    }
    for (const auto &report : reports.http) {
        if (!report.error.empty()) {
            return report.error;
        }
    }
    return "";
}

} // namespace

// The minimal reproducer: a session the server closes has no read
// outstanding, so nothing but the close handshake's completion can run the
// drop path. When it does not, the WsSession is destroyed while the hub
// still lists it as the user's live socket - the next attach of that user
// locks the write mutex of freed memory ("mutex lock failed: Invalid
// argument").
TEST(ReconnectStorm, ServerClosedSessionLeavesHub) {
    server::Limits limits;
    limits.envelopesPerMinute = kRateBudget;
    StormFixture fixture("server-closed", limits);
    StormFixture::seedUser(fixture.store(), "anna", "token-anna");

    EXPECT_EQ(runCycle("token-anna", fixture.port(), kDepartServerClose), "");
    EXPECT_EQ(fixture.attachCount(), 1);

    // The server ended the connection: anna is offline, her session
    // reported its drop, and nobody stays registered.
    EXPECT_TRUE(fixture.waitUntilSettled())
        << "a session the server closed is still registered as online";

    // The reconnect of the rehearsal: the same user attaches again.
    EXPECT_EQ(runCycle("token-anna", fixture.port(), kDepartAbruptDrop), "");
    EXPECT_EQ(fixture.attachCount(), 2);
    EXPECT_TRUE(fixture.waitUntilSettled());
}

// The storm: connect/disconnect churn from several concurrent clients, each
// leaving by the server's close, an abrupt drop and a close handshake,
// while a burst of concurrent GET /api/v1/users and GET /api/v1/turn
// requests is in flight.
TEST(ReconnectStorm, ChurnAndHttpBurstKeepTheHubConsistent) {
    server::Limits limits;
    limits.envelopesPerMinute = kRateBudget;
    StormFixture fixture("storm", limits);
    const std::array<std::string, kWsClients> users{
        "storm-anna",
        "storm-eugene",
        "storm-tatsiana",
    };
    for (const auto &user : users) {
        StormFixture::seedUser(fixture.store(), user, "token-" + user);
    }

    const auto reports = runStorm(users, fixture);
    const auto failure = firstFailure(users, reports);
    EXPECT_TRUE(failure.empty()) << failure;

    // Conservation: every attached session reported exactly one drop, so
    // nobody stays registered once the storm is over.
    EXPECT_TRUE(fixture.waitUntilSettled())
        << "attached " << fixture.attachCount() << ", dropped "
        << fixture.dropCount()
        << ", still online: " << fixture.onlineUsers().size();

    // The hub is still fully functional: every user can come back.
    for (const auto &user : users) {
        EXPECT_EQ(runCycle("token-" + user, fixture.port(), kDepartAbruptDrop),
                  "")
            << user;
    }
    EXPECT_EQ(fixture.attachCount(),
              static_cast<int>(users.size()) * (kCyclesPerClient + 1));
    EXPECT_TRUE(fixture.waitUntilSettled());
}
