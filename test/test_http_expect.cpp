// Uploads of 1,024 bytes or more ask the server first (Expect: 100-continue).
// Every connection goes to this machine.
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "support/self_signed_certificate.hpp"

#include <httplib.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

namespace tls = httplib::tls;
using TlsContext = std::unique_ptr<void, decltype(&tls::free_context)>;
using TlsSession = std::unique_ptr<void, decltype(&tls::free_session)>;

// The server gives up well before the client does, so a client that holds back
// the body until its own read timeout fails.
constexpr int kServerPatienceSeconds = 6;
constexpr int kClientReadTimeoutSeconds = 20;

constexpr std::size_t kTickets = 8;
constexpr std::chrono::milliseconds kTicketGap{600};

class Socket {
  public:
    explicit Socket(int fd) : fd_(fd) {
        REQUIRE(fd_ >= 0);
    }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    ~Socket() {
        ::close(fd_);
    }
    int get() const {
        return fd_;
    }

  private:
    int fd_;
};

void prepare(int fd, int patience_seconds) {
    const timeval limit{patience_seconds, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
#if defined(SO_NOSIGPIPE)
    const int on = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
}

const pulp::test::SelfSignedCertificate& certificate() {
    static const auto made = pulp::test::make_self_signed_certificate();
    return made;
}

TlsContext server_context() {
    TlsContext context(tls::create_server_context(), &tls::free_context);
    REQUIRE(context);
    REQUIRE(tls::set_server_cert_pem(context.get(), certificate().cert_pem.c_str(),
                                     certificate().key_pem.c_str(), nullptr));
    return context;
}

enum class Reply { ignores_expect, accepts, refuses, refuses_in_parts, malformed, impatient };

// Longer than the client waits for a reply before it sends the body.
constexpr auto kPause = std::chrono::milliseconds(CPPHTTPLIB_EXPECT_100_TIMEOUT_MSECOND + 500);

// Serves one TLS request. Session tickets are held back until the request's
// headers have arrived, so they reach a client that already waits for a reply.
class UploadServer {
  public:
    struct Seen {
        std::string headers;
        std::string body;
        std::size_t body_before_reply = 0;
        std::size_t tickets = 0;
        std::size_t tickets_before_body = 0;
    };

    UploadServer(Reply reply, bool tickets, std::size_t body_size)
        : listener_(::socket(AF_INET, SOCK_STREAM, 0)), context_(server_context()), reply_(reply),
          body_size_(body_size) {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof address;
        REQUIRE(::bind(listener_.get(), reinterpret_cast<sockaddr*>(&address), size) == 0);
        REQUIRE(::listen(listener_.get(), 1) == 0);
        REQUIRE(::getsockname(listener_.get(), reinterpret_cast<sockaddr*>(&address), &size) == 0);
        port_ = ntohs(address.sin_port);
        if (tickets) {
            auto* conf = &static_cast<tls::impl::MbedTlsContext*>(context_.get())->conf;
            mbedtls_ssl_conf_new_session_tickets(conf, kTickets);
            mbedtls_ssl_conf_session_tickets_cb(
                conf, &write_ticket,
                [](void*, mbedtls_ssl_session*, unsigned char*, std::size_t) {
                    return MBEDTLS_ERR_SSL_BAD_INPUT_DATA;
                },
                this);
        }
        served_ = std::async(std::launch::async, [this] { return serve(); });
    }
    int port() const {
        return port_;
    }
    // Waits for the end of the connection.
    Seen seen() {
        return served_.get();
    }

  private:
    // Called just before the tickets are sent, after the rest of the handshake.
    static int write_ticket(void* self, const mbedtls_ssl_session*, unsigned char* start,
                            const unsigned char* end, std::size_t* size, std::uint32_t* lifetime) {
        *size = 16;
        *lifetime = 3600;
        if (end - start < 16)
            return MBEDTLS_ERR_SSL_BUFFER_TOO_SMALL;
        std::fill_n(start, *size, static_cast<unsigned char>('t'));
        static_cast<UploadServer*>(self)->holding_ = true;
        return 0;
    }
    static int send(void* self, const unsigned char* data, std::size_t size) {
        auto& server = *static_cast<UploadServer*>(self);
        if (!server.holding_)
            return tls::impl::mbedtls_net_send_cb(&server.client_, data, size);
        server.held_.emplace_back(reinterpret_cast<const char*>(data), size);
        return static_cast<int>(size);
    }
    static int receive(void* self, unsigned char* data, std::size_t size) {
        return tls::impl::mbedtls_net_recv_cb(&static_cast<UploadServer*>(self)->client_, data,
                                              size);
    }

    bool body_arrives_within(std::chrono::milliseconds wait) const {
        pollfd waiting{client_, POLLIN, 0};
        return ::poll(&waiting, 1, static_cast<int>(wait.count())) == 1;
    }

    Seen serve() {
        Seen seen;
        pollfd waiting{listener_.get(), POLLIN, 0};
        if (::poll(&waiting, 1, kServerPatienceSeconds * 1000) != 1)
            return seen;
        const Socket client(::accept(listener_.get(), nullptr, nullptr));
        client_ = client.get();
        prepare(client_, kServerPatienceSeconds);
        const TlsSession session(tls::create_session(context_.get(), client_), &tls::free_session);
        if (!session)
            return seen;
        mbedtls_ssl_set_bio(&static_cast<tls::impl::MbedTlsSession*>(session.get())->ssl, this,
                            &send, &receive, nullptr);
        if (tls::accept(session.get()).code != tls::ErrorCode::Success)
            return seen;

        std::string request;
        const auto read_more = [&] {
            std::array<char, 4096> buffer;
            tls::TlsError error;
            const auto size = tls::read(session.get(), buffer.data(), buffer.size(), error);
            if (size > 0)
                request.append(buffer.data(), static_cast<std::size_t>(size));
            return size > 0;
        };
        const auto say = [&](std::string_view text) {
            tls::TlsError error;
            tls::write(session.get(), text.data(), text.size(), error);
        };

        while (request.find("\r\n\r\n") == std::string::npos)
            if (!read_more())
                return seen;
        const auto body = request.find("\r\n\r\n") + 4;
        seen.headers = request.substr(0, body);
        seen.body_before_reply = request.size() - body;

        holding_ = false;
        // Spread out, so that waiting anew after each one would take longer than
        // all of them. The body must come before the last.
        bool waiting_for_body = reply_ == Reply::ignores_expect;
        for (const auto& ticket : held_) {
            waiting_for_body = waiting_for_body && !body_arrives_within(kTicketGap);
            seen.tickets_before_body += waiting_for_body;
            send(this, reinterpret_cast<const unsigned char*>(ticket.data()), ticket.size());
        }
        seen.tickets = held_.size();

        constexpr std::string_view refusal =
            "HTTP/1.1 413 Too Large\r\nContent-Length: 2\r\n\r\nno";
        if (reply_ == Reply::refuses) {
            say(refusal);
        } else if (reply_ == Reply::refuses_in_parts) {
            say(refusal.substr(0, 10));
            std::this_thread::sleep_for(kPause);
            say(refusal.substr(10));
        } else {
            if (reply_ == Reply::malformed)
                say("garbage\r\n");
            if (reply_ == Reply::accepts)
                say("HTTP/1.1 100 Continue\r\n\r\n");
            // Ends before the usual wait does.
            if (reply_ == Reply::impatient && !body_arrives_within(kPause / 2))
                return seen;
            bool open = true;
            while (open && request.size() < body + body_size_)
                open = read_more();
            // The client's own limit applies again, so it still waits for this.
            if (reply_ == Reply::ignores_expect)
                std::this_thread::sleep_for(kPause);
            if (open)
                say("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
        }
        while (read_more()) {
        }
        seen.body = request.substr(body);
        return seen;
    }

    const Socket listener_;
    const TlsContext context_;
    const Reply reply_;
    const std::size_t body_size_;
    int port_ = 0;
    // Used only by the serving thread.
    socket_t client_ = INVALID_SOCKET;
    bool holding_ = false;
    std::vector<std::string> held_;
    std::future<Seen> served_;
};

struct Outcome {
    httplib::Result result;
    UploadServer::Seen seen;
    bool blocking; // the socket, when the final response arrived
};

Outcome upload(Reply reply, bool tickets, const std::string& body,
               std::chrono::milliseconds limit = std::chrono::seconds(kClientReadTimeoutSeconds)) {
    UploadServer server(reply, tickets, body.size());
    httplib::SSLClient client("localhost", server.port());
    client.load_ca_cert_store(certificate().cert_pem.data(), certificate().cert_pem.size());
    int socket = -1;
    client.set_socket_options([&](int fd) {
        prepare(fd, 0);
        socket = fd;
    });
    client.set_read_timeout(limit);
    bool blocking = false;
    httplib::Request request;
    request.method = "POST";
    request.path = "/";
    request.body = body;
    request.response_handler = [&](const httplib::Response&) {
        blocking = (::fcntl(socket, F_GETFL) & O_NONBLOCK) == 0;
        return true;
    };
    auto result = client.send(request);
    client.stop();
    return {std::move(result), server.seen(), blocking};
}

} // namespace

TEST_CASE("A large TLS upload reaches the server whatever it says to Expect",
          "[runtime][http][tls][expect]") {
    const bool tickets = GENERATE(false, true);
    const auto reply = GENERATE(Reply::ignores_expect, Reply::accepts, Reply::refuses,
                                Reply::refuses_in_parts, Reply::malformed);
    CAPTURE(tickets, static_cast<int>(reply));

    const std::string body(CPPHTTPLIB_EXPECT_100_THRESHOLD, 'u');
    const auto [result, seen, blocking] = upload(reply, tickets, body);
    CAPTURE(httplib::to_string(result.error()));
    REQUIRE(seen.tickets == (tickets ? kTickets : 0));
    REQUIRE(seen.tickets_before_body < kTickets);
    REQUIRE((seen.tickets_before_body > 0) == (tickets && reply == Reply::ignores_expect));
    REQUIRE(seen.headers.find("Expect: 100-continue\r\n") != std::string::npos);
    REQUIRE(seen.body_before_reply == 0);
    if (reply == Reply::malformed) {
        REQUIRE(result.error() == httplib::Error::Read);
        REQUIRE(seen.body.empty());
        return;
    }
    REQUIRE(result);
    REQUIRE(blocking);
    if (reply != Reply::ignores_expect && reply != Reply::accepts) {
        REQUIRE(result->status == 413);
        REQUIRE(result->body == "no");
        REQUIRE(seen.body.empty());
    } else {
        REQUIRE(result->status == 200);
        REQUIRE(result->body == "ok");
        REQUIRE(seen.body == body);
    }
}

TEST_CASE("The wait before a TLS upload keeps to a shorter read timeout",
          "[runtime][http][tls][expect]") {
    const std::string body(CPPHTTPLIB_EXPECT_100_THRESHOLD, 'u');
    const auto seen = upload(Reply::impatient, false, body, std::chrono::milliseconds(100)).seen;
    REQUIRE(seen.body == body);
}

TEST_CASE("A small TLS upload is sent without asking", "[runtime][http][tls][expect]") {
    const bool tickets = GENERATE(false, true);
    CAPTURE(tickets);

    const std::string body(CPPHTTPLIB_EXPECT_100_THRESHOLD - 1, 'u');
    const auto [result, seen, blocking] = upload(Reply::ignores_expect, tickets, body);
    CAPTURE(httplib::to_string(result.error()));
    REQUIRE(seen.tickets == (tickets ? kTickets : 0));
    REQUIRE(seen.headers.find("Expect") == std::string::npos);
    REQUIRE(seen.body == body);
    REQUIRE(result);
    REQUIRE(result->status == 200);
    REQUIRE(result->body == "ok");
}

TEST_CASE("Reading no bytes from a TLS connection does not wait", "[runtime][http][tls]") {
    std::array<int, 2> ends{};
    REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, ends.data()) == 0);
    const Socket near(ends[0]), far(ends[1]);
    // Ends the read, with an error, if it does wait.
    prepare(near.get(), 2);
    prepare(far.get(), kServerPatienceSeconds);
    const auto accepting = server_context();
    const TlsContext connecting(tls::create_client_context(), &tls::free_context);
    REQUIRE(connecting);
    REQUIRE(tls::load_ca_pem(connecting.get(), certificate().cert_pem.data(),
                             certificate().cert_pem.size()));
    const TlsSession server(tls::create_session(accepting.get(), far.get()), &tls::free_session);
    const TlsSession client(tls::create_session(connecting.get(), near.get()), &tls::free_session);
    REQUIRE(server);
    REQUIRE(client);
    REQUIRE(tls::set_sni(client.get(), "localhost"));
    auto accepted = std::async(std::launch::async, [&] { return tls::accept(server.get()).code; });
    REQUIRE(tls::connect(client.get()).code == tls::ErrorCode::Success);
    REQUIRE(accepted.get() == tls::ErrorCode::Success);

    char byte = 0;
    tls::TlsError error;
    REQUIRE(tls::read(client.get(), &byte, 0, error) == 0);
    REQUIRE(error.code == tls::ErrorCode::Success);
}
