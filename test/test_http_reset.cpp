// Dropped connections in the runtime's HTTP clients. Every connection goes to
// this machine.
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "http_transport.hpp"
#include "support/self_signed_certificate.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

extern char** environ;

using namespace std::chrono_literals;
using namespace pulp::runtime;
namespace fs = std::filesystem;

namespace {

using Clock = std::chrono::steady_clock;

class Socket {
  public:
    explicit Socket(int fd = -1) : fd_(fd) {}
    Socket(Socket&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Socket& operator=(Socket&&) = delete;
    ~Socket() {
        if (fd_ >= 0)
            ::close(fd_);
    }
    int get() const {
        return fd_;
    }
    // Closes with a reset instead of an orderly end.
    void reset() {
        const linger now{1, 0};
        ::setsockopt(fd_, SOL_SOCKET, SO_LINGER, &now, sizeof now);
        ::close(std::exchange(fd_, -1));
    }

  private:
    int fd_;
};

sockaddr_in local_address(int port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<std::uint16_t>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return address;
}

class Listener {
  public:
    explicit Listener(int backlog = 64) : socket_(::socket(AF_INET, SOCK_STREAM, 0)) {
        auto address = local_address(0);
        socklen_t size = sizeof address;
        REQUIRE(::bind(socket_.get(), reinterpret_cast<sockaddr*>(&address), size) == 0);
        REQUIRE(::listen(socket_.get(), backlog) == 0);
        REQUIRE(::getsockname(socket_.get(), reinterpret_cast<sockaddr*>(&address), &size) == 0);
        port_ = ntohs(address.sin_port);
    }
    int port() const {
        return port_;
    }
    bool has_connection(std::chrono::milliseconds wait) const {
        pollfd waiting{socket_.get(), POLLIN, 0};
        return ::poll(&waiting, 1, static_cast<int>(wait.count())) > 0;
    }

  protected:
    Socket socket_;

  private:
    int port_ = 0;
};

// Passes bytes between a client and a local server, and resets the client's
// connection once it has passed the given number of bytes in one direction.
class ResetRelay : public Listener {
  public:
    static constexpr std::size_t never = static_cast<std::size_t>(-1);

    ResetRelay(int server_port, std::size_t from_client, std::size_t from_server)
        : server_port_(server_port), from_client_(from_client), from_server_(from_server),
          thread_([this] { run(); }) {}
    ~ResetRelay() {
        stop_ = true;
        thread_.join();
    }
    int resets() const {
        return resets_;
    }

  private:
    void run() {
        while (!stop_)
            if (has_connection(20ms))
                serve(Socket(::accept(socket_.get(), nullptr, nullptr)));
    }
    void reset(Socket& client) {
        client.reset();
        ++resets_;
    }
    void serve(Socket client) {
        if (from_client_ == 0)
            return reset(client);
        Socket server(::socket(AF_INET, SOCK_STREAM, 0));
        const auto address = local_address(server_port_);
        if (::connect(server.get(), reinterpret_cast<const sockaddr*>(&address), sizeof address))
            return;
        std::size_t up = 0, down = 0;
        std::array<char, 4096> buffer;
        while (!stop_) {
            std::array<pollfd, 2> ready{{{client.get(), POLLIN, 0}, {server.get(), POLLIN, 0}}};
            if (::poll(ready.data(), ready.size(), 20) <= 0)
                continue;
            for (int side = 0; side < 2; ++side) {
                if (!ready[side].revents)
                    continue;
                const auto size = ::recv(ready[side].fd, buffer.data(), buffer.size(), 0);
                if (size <= 0)
                    return;
                for (ssize_t sent = 0; sent < size;) {
                    const auto part = ::send(ready[1 - side].fd, buffer.data() + sent,
                                             static_cast<std::size_t>(size - sent), 0);
                    if (part <= 0)
                        return;
                    sent += part;
                }
                (side == 0 ? up : down) += static_cast<std::size_t>(size);
                if (up >= from_client_ || down >= from_server_) {
                    // The kernel may ignore a reset that overtakes data still
                    // on its way, so let the client read what was sent.
                    std::this_thread::sleep_for(50ms);
                    return reset(client);
                }
            }
        }
    }

    const int server_port_;
    const std::size_t from_client_, from_server_;
    std::atomic<bool> stop_{false};
    std::atomic<int> resets_{0};
    std::thread thread_;
};

const pulp::test::SelfSignedCertificate& certificate() {
    static const auto made = pulp::test::make_self_signed_certificate();
    return made;
}

constexpr std::size_t kBodySize = 4 * 1024 * 1024;

// The same routes over plain HTTP or TLS.
class Server {
  public:
    explicit Server(bool tls) : tls_(tls) {
        if (tls)
            server_ = std::make_unique<httplib::SSLServer>(httplib::SSLServer::PemMemory{
                certificate().cert_pem.c_str(), certificate().cert_pem.size(),
                certificate().key_pem.c_str(), certificate().key_pem.size(), nullptr, 0, nullptr});
        else
            server_ = std::make_unique<httplib::Server>();
        server_->Get("/body", [](const httplib::Request&, httplib::Response& response) {
            response.set_content(std::string(kBodySize, 'd'), "application/octet-stream");
        });
        server_->Post("/upload", [](const httplib::Request& request, httplib::Response& response) {
            response.set_content(std::to_string(request.body.size()), "text/plain");
        });
        port_ = server_->bind_to_any_port("127.0.0.1");
        thread_ = std::thread([this] { server_->listen_after_bind(); });
        server_->wait_until_ready();
    }
    ~Server() {
        server_->stop();
        thread_.join();
    }
    int port() const {
        return port_;
    }
    std::string url(const std::string& path, int port = 0) const {
        return (tls_ ? "https://localhost:" : "http://localhost:") +
               std::to_string(port ? port : port_) + path;
    }

  private:
    const bool tls_;
    std::unique_ptr<httplib::Server> server_;
    int port_ = 0;
    std::thread thread_;
};

namespace tls = httplib::tls;
using TlsContext = std::unique_ptr<void, decltype(&tls::free_context)>;
using TlsSession = std::unique_ptr<void, decltype(&tls::free_session)>;

TlsContext server_context() {
    TlsContext context(tls::create_server_context(), &tls::free_context);
    REQUIRE(context);
    REQUIRE(tls::set_server_cert_pem(context.get(), certificate().cert_pem.c_str(),
                                     certificate().key_pem.c_str(), nullptr));
    return context;
}

bool send_text(tls::session_t session, const std::string& text) {
    tls::TlsError error;
    return tls::write(session, text.data(), text.size(), error) ==
           static_cast<ssize_t>(text.size());
}

constexpr const char* kEarlyBody = "the whole answer";

// Answers one TLS request once it has read the given part of the request's
// body, and only then reads the rest.
class EarlyAnswer : public Listener {
  public:
    explicit EarlyAnswer(std::size_t body_before_answer)
        : context_(server_context()), body_before_answer_(body_before_answer) {
        // Small enough that the client cannot send a large body at once.
        const int size = 64 * 1024;
        REQUIRE(::setsockopt(socket_.get(), SOL_SOCKET, SO_RCVBUF, &size, sizeof size) == 0);
        served_ = std::async(std::launch::async, [this] { return serve(); });
    }
    bool served() {
        return served_.get();
    }

  private:
    bool serve() {
        if (!has_connection(10s))
            return false;
        const Socket client(::accept(socket_.get(), nullptr, nullptr));
        const timeval limit{10, 0};
        ::setsockopt(client.get(), SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
        detail::prepare_http_socket(client.get());
        const TlsSession session(tls::create_session(context_.get(), client.get()),
                                 &tls::free_session);
        if (!session || tls::accept(session.get()).code != tls::ErrorCode::Success)
            return false;

        std::string request;
        const auto read_more = [&] {
            std::array<char, 16 * 1024> buffer;
            tls::TlsError error;
            const auto size = tls::read(session.get(), buffer.data(), buffer.size(), error);
            if (size > 0)
                request.append(buffer.data(), static_cast<std::size_t>(size));
            return size > 0;
        };
        while (request.find("\r\n\r\n") == std::string::npos)
            if (!read_more())
                return false;
        if (request.find("100-continue") != std::string::npos &&
            !send_text(session.get(), "HTTP/1.1 100 Continue\r\n\r\n"))
            return false;
        const auto body = request.find("\r\n\r\n") + 4;
        while (request.size() < body + body_before_answer_)
            if (!read_more())
                return false;
        const std::string answer = kEarlyBody;
        if (!send_text(session.get(), "HTTP/1.1 200 Early\r\nContent-Length: " +
                                          std::to_string(answer.size()) + "\r\n\r\n" + answer))
            return false;
        while (read_more()) {
        }
        return true;
    }

    TlsContext context_;
    const std::size_t body_before_answer_;
    std::future<bool> served_;
};

class TemporaryFolder {
  public:
    TemporaryFolder() {
        std::string name = (fs::temp_directory_path() / "pulp-http-transport-XXXXXX").string();
        REQUIRE(::mkdtemp(name.data()) != nullptr);
        path = name;
        std::ofstream(path / "ca.pem") << certificate().cert_pem;
    }
    ~TemporaryFolder() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
    fs::path path;
};

std::string own_path() {
#if defined(__APPLE__)
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string path(size, '\0');
    REQUIRE(_NSGetExecutablePath(path.data(), &size) == 0);
    return path.c_str();
#else
    return fs::read_symlink("/proc/self/exe").string();
#endif
}

constexpr const char* kChildCase = "HTTP transport: one request in a child process";

// Runs one request in a new process in which SIGPIPE has its default action,
// as it has in most hosts. The local servers here ignore it for this process.
// Returns the wait status.
int run_child(const std::string& mode, const std::string& url, const std::string& folder,
              const std::string& expected) {
    std::vector<std::string> settings{"PULP_HTTP_CHILD_MODE=" + mode, "PULP_HTTP_CHILD_URL=" + url,
                                      "PULP_HTTP_CHILD_FOLDER=" + folder,
                                      "PULP_HTTP_CHILD_EXPECTED=" + expected};
    std::vector<char*> environment;
    for (auto& setting : settings)
        environment.push_back(setting.data());
    for (char** entry = environ; *entry; ++entry)
        environment.push_back(*entry);
    environment.push_back(nullptr);

    posix_spawnattr_t attributes;
    REQUIRE(posix_spawnattr_init(&attributes) == 0);
    sigset_t defaults;
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGPIPE);
    REQUIRE(posix_spawnattr_setsigdefault(&attributes, &defaults) == 0);
    REQUIRE(posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGDEF) == 0);
    auto path = own_path();
    std::string name = kChildCase;
    std::array<char*, 3> arguments{path.data(), name.data(), nullptr};
    pid_t child = 0;
    const int spawned = posix_spawn(&child, path.c_str(), nullptr, &attributes, arguments.data(),
                                    environment.data());
    posix_spawnattr_destroy(&attributes);
    REQUIRE(spawned == 0);

    int status = 0;
    for (const auto limit = Clock::now() + 30s; ::waitpid(child, &status, WNOHANG) == 0;) {
        if (Clock::now() > limit) {
            ::kill(child, SIGKILL);
            ::waitpid(child, &status, 0);
            FAIL("the child process did not end");
        }
        std::this_thread::sleep_for(5ms);
    }
    return status;
}

HttpRequest get(const std::string& url) {
    HttpRequest request;
    request.url = url;
    request.timeout_seconds = 10;
    return request;
}

} // namespace

// Not a test of its own: `run_child` starts it by name.
TEST_CASE("HTTP transport: one request in a child process", "[.][http-transport-child]") {
    const auto setting = [](const char* name) {
        const char* value = std::getenv(name);
        REQUIRE(value != nullptr);
        return std::string(value);
    };
    const auto mode = setting("PULP_HTTP_CHILD_MODE");
    const auto url = setting("PULP_HTTP_CHILD_URL");
    const fs::path folder = setting("PULP_HTTP_CHILD_FOLDER");
    const bool succeeds = setting("PULP_HTTP_CHILD_EXPECTED") == "success";

    struct sigaction current{};
    REQUIRE(::sigaction(SIGPIPE, nullptr, &current) == 0);
    REQUIRE(current.sa_handler == SIG_DFL);

    if (mode == "download") {
        const DownloadRequest request{.url = url,
                                      .dest = folder / "download.bin",
                                      .resume = false,
                                      .timeout_seconds = 10,
                                      .allow_unverified = true};
        const auto result = detail::download_file_trusting(request, (folder / "ca.pem").string());
        CAPTURE(result.error);
        REQUIRE(result.ok == succeeds);
        REQUIRE(result.error.starts_with("http error") != succeeds);
    } else {
        auto request = get(url);
        if (mode == "upload") {
            request.method = "POST";
            request.body.assign(kBodySize, 'u');
        }
        std::ifstream ca(folder / "ca.pem");
        const std::string pem{std::istreambuf_iterator<char>(ca), {}};
        const auto response = detail::http_request_trusting(request, pem);
        CAPTURE(response.error, response.status_code);
        REQUIRE(response.ok() == succeeds);
        REQUIRE(response.error.empty() == succeeds);
    }
}

TEST_CASE("A dropped connection is an error and does not end the process",
          "[runtime][http][reset]") {
    const bool tls = GENERATE(false, true);
    struct Moment {
        const char* name;
        const char* mode;
        const char* path;
        std::size_t from_client, from_server;
    };
    constexpr auto never = ResetRelay::never;
    const auto moment = GENERATE_COPY(values<Moment>({
        {"no reset, request", "request", "/body", never, never},
        {"no reset, upload", "upload", "/upload", never, never},
        {"no reset, download", "download", "/body", never, never},
        {"before the first write, request", "request", "/body", 0, never},
        {"before the first write, download", "download", "/body", 0, never},
        {"during the upload", "upload", "/upload", 256 * 1024, never},
        {"during the response, request", "request", "/body", never, 256 * 1024},
        {"during the response, download", "download", "/body", never, 256 * 1024},
    }));
    CAPTURE(tls, moment.name);

    const TemporaryFolder folder;
    const Server server(tls);
    const ResetRelay relay(server.port(), moment.from_client, moment.from_server);
    const bool resets = moment.from_client != never || moment.from_server != never;
    // Without TLS the first write often gets out just before the reset arrives,
    // so one attempt would rarely meet the case.
    const int attempts = !tls && moment.from_client == 0 ? 30 : 1;
    for (int attempt = 0; attempt < attempts; ++attempt) {
        const int status = run_child(moment.mode, server.url(moment.path, relay.port()),
                                     folder.path.string(), resets ? "error" : "success");
        const int ended_by_signal = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
        CAPTURE(attempt);
        REQUIRE(ended_by_signal == 0);
        REQUIRE(WEXITSTATUS(status) == 0);
    }
    REQUIRE(relay.resets() == (resets ? attempts : 0));
}

TEST_CASE("Checking a TLS connection keeps the data that has arrived", "[runtime][http][tls]") {
    std::array<int, 2> ends{};
    REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, ends.data()) == 0);
    const Socket near(ends[0]), far(ends[1]);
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

    const std::string text = GENERATE("H", "HTTP/1.1 200 OK");
    const std::size_t piece = GENERATE(1, 64);
    CAPTURE(text, piece);
    REQUIRE_FALSE(tls::is_peer_closed(client.get(), near.get()));
    REQUIRE(send_text(server.get(), text));
    // The second check must not replace what the first one kept.
    REQUIRE_FALSE(tls::is_peer_closed(client.get(), near.get()));
    REQUIRE_FALSE(tls::is_peer_closed(client.get(), near.get()));
    REQUIRE(tls::pending(client.get()) == static_cast<int>(text.size()));

    std::string received;
    while (tls::pending(client.get()) > 0) {
        std::array<char, 64> buffer;
        tls::TlsError error;
        const auto size = tls::read(client.get(), buffer.data(), piece, error);
        REQUIRE(size > 0);
        received.append(buffer.data(), static_cast<std::size_t>(size));
    }
    REQUIRE(received == text);
}

TEST_CASE("A TLS answer that arrives before the client looks for it is read in full",
          "[runtime][http][tls]") {
    const std::string body = "field=value";
    EarlyAnswer server(body.size());
    httplib::SSLClient client("localhost", server.port());
    client.load_ca_cert_store(certificate().cert_pem.data(), certificate().cert_pem.size());
    client.set_read_timeout(10);
    int fd = -1;
    client.set_socket_options([&](int socket) { fd = socket; });

    // Runs between the end of the request and the check of the connection, and
    // holds the client there until the answer has arrived.
    bool arrived = false;
    const auto result = client.Post("/", body, "text/plain", [&](std::size_t, std::size_t) {
        pollfd waiting{fd, POLLIN, 0};
        arrived = ::poll(&waiting, 1, 10000) == 1;
        return true;
    });
    REQUIRE(arrived);
    CAPTURE(httplib::to_string(result.error()));
    REQUIRE(result);
    REQUIRE(result->version == "HTTP/1.1");
    REQUIRE(result->status == 200);
    REQUIRE(result->reason == "Early");
    REQUIRE(result->body == kEarlyBody);
    client.stop();
    REQUIRE(server.served());
}

TEST_CASE("A TLS answer that arrives during the upload is read in full", "[runtime][http][tls]") {
    EarlyAnswer server(1);
    HttpRequest request;
    request.url = "https://localhost:" + std::to_string(server.port()) + "/upload";
    request.method = "POST";
    request.body = std::string(4 * kBodySize, 'u');
    request.timeout_seconds = 10;
    const auto response = detail::http_request_trusting(request, certificate().cert_pem);
    CAPTURE(response.error);
    REQUIRE(response.status_code == 200);
    REQUIRE(response.body == kEarlyBody);
    REQUIRE(server.served());
}

#if defined(SO_NOSIGPIPE)
TEST_CASE("A socket that cannot be made safe is closed and refused", "[runtime][http][reset]") {
    // Not a socket, so the option cannot be set.
    std::array<int, 2> ends{};
    REQUIRE(::pipe(ends.data()) == 0);
    const Socket other(ends[1]);
    REQUIRE_THROWS_AS(detail::prepare_http_socket(ends[0]), detail::HttpSocketRefused);
    REQUIRE(::fcntl(ends[0], F_GETFD) == -1);
}
#endif
