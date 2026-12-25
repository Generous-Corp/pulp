// Links and asynchronous file dialogs on Linux, against a stand-in xdg-open on
// PATH and a stand-in desktop portal on the session bus. The portal tests need
// a bus of their own: run them under `dbus-run-session`.

#include <pulp/platform/dbus.hpp>
#include <pulp/platform/file_dialog.hpp>
#include <pulp/platform/main_thread.hpp>
#include <pulp/platform/open_url.hpp>
#include <pulp/platform/reveal_in_file_manager.hpp>

#include <catch2/catch_test_macros.hpp>

#include <poll.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace pulp::platform;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

template <typename Pred> bool wait_until(Pred done, std::chrono::milliseconds limit = 10s) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!done()) {
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        std::this_thread::sleep_for(5ms);
    }
    return true;
}

class ScopedEnv {
  public:
    ScopedEnv(const char* name, const std::string& value) : name_(name) {
        if (const char* old = std::getenv(name))
            old_ = old;
        ::setenv(name, value.c_str(), 1);
    }
    ~ScopedEnv() {
        if (old_)
            ::setenv(name_, old_->c_str(), 1);
        else
            ::unsetenv(name_);
    }

  private:
    const char* name_;
    std::optional<std::string> old_;
};

// A directory whose xdg-open writes its argument and LD_LIBRARY_PATH to a file.
struct FakeOpener {
    fs::path dir = fs::temp_directory_path() / ("pulp-xdg-open-" + std::to_string(::getpid()));
    fs::path log = dir / "log";
    FakeOpener() {
        fs::create_directories(dir);
        std::ofstream(dir / "xdg-open")
            << "#!/bin/sh\n"
            << "printf '%s|%s' \"$1\" \"${LD_LIBRARY_PATH-unset}\" > '" << log.string()
            << ".part'\nmv '" << log.string() << ".part' '" << log.string() << "'\n";
        fs::permissions(dir / "xdg-open", fs::perms::owner_all);
    }
    ~FakeOpener() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    std::string wait_for_log() const {
        wait_until([&] { return fs::exists(log); });
        std::ifstream in(log);
        return {std::istreambuf_iterator<char>(in), {}};
    }
};

// A host's UI loop that only watches descriptors, which is what a posted
// completion needs.
class FdLoop final : public HostRunLoop {
  public:
    bool on_ui_thread() const override {
        return std::this_thread::get_id() == ui_;
    }
    std::uint64_t add_timer(std::chrono::milliseconds, std::function<void()>) override {
        return next_++;
    }
    void remove_timer(std::uint64_t) override {}
    std::uint64_t add_fd(int fd, std::function<void()> readable) override {
        fds_[next_] = {fd, std::move(readable)};
        return next_++;
    }
    void remove_fd(std::uint64_t id) override {
        fds_.erase(id);
    }

    void poll_once() {
        const auto fds = fds_; // a callback may remove its own entry
        for (const auto& [id, entry] : fds) {
            pollfd p{entry.first, POLLIN, 0};
            if (fds_.count(id) != 0 && ::poll(&p, 1, 0) > 0)
                entry.second();
        }
    }

  private:
    std::thread::id ui_ = std::this_thread::get_id();
    std::map<std::uint64_t, std::pair<int, std::function<void()>>> fds_;
    std::uint64_t next_ = 1;
};

struct RegisteredLoop {
    FdLoop loop;
    HostRunLoopToken token = register_host_run_loop(loop);
    ~RegisteredLoop() {
        withdraw();
    }
    void withdraw() {
        if (token != 0)
            unregister_host_run_loop(token);
        token = 0;
    }
    template <typename Pred> bool run_until(Pred done) {
        return wait_until([&] {
            loop.poll_once();
            return done();
        });
    }
};

// Owns org.freedesktop.portal.Desktop and answers FileChooser calls the way
// the real portal does: a request path at once, the choice later as a signal.
class FakePortal {
  public:
    enum class Answer { choose, dismiss, wait };

    std::atomic<bool> asked{false};
    std::atomic<bool> closed{false};
    std::atomic<bool> answered{false};

    explicit FakePortal(Answer answer, std::vector<std::string> uris = {})
        : answer_(answer), uris_(std::move(uris)) {
        usable_ = bus_.connect_session() && own_name() &&
                  bus_.register_object(kDesktop, [this](DBus::CallContext& c) { return ask(c); }) &&
                  bus_.register_object(kRequest, [this](DBus::CallContext& c) {
                      closed = c.member() == "Close";
                      c.reply();
                      return true;
                  });
        if (usable_)
            thread_ = std::thread([this] { serve(); });
    }
    ~FakePortal() {
        stop_ = true;
        if (thread_.joinable())
            thread_.join();
    }
    void answer(Answer answer) {
        answer_ = answer;
    }
    bool usable() const {
        return usable_;
    }
    std::string method() {
        std::lock_guard lock(mutex_);
        return method_;
    }
    std::string title() {
        std::lock_guard lock(mutex_);
        return title_;
    }
    std::vector<std::string> options() {
        std::lock_guard lock(mutex_);
        return options_;
    }

  private:
    static constexpr const char* kDesktop = "/org/freedesktop/portal/desktop";
    static constexpr const char* kRequest = "/org/freedesktop/portal/desktop/request/t/1";

    bool own_name() {
        return bus_.call_method(
                   "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                   "RequestName",
                   [](DBus::Writer& w) {
                       w.append_string("org.freedesktop.portal.Desktop");
                       w.append_uint32(4); // do not queue behind a real portal
                   },
                   [this](DBus::Reader& r) { r.read_uint32(owned_); }, 2000) &&
               owned_ == 1;
    }

    bool ask(DBus::CallContext& call) {
        {
            std::lock_guard lock(mutex_);
            method_ = call.member();
            std::string parent;
            DBus::Reader options, entry;
            call.args().read_string(parent);
            call.args().read_string(title_);
            if (call.args().recurse(options)) {
                do {
                    std::string key;
                    if (options.recurse(entry) && entry.read_string(key))
                        options_.push_back(key);
                } while (options.next());
            }
        }
        DBus::Writer reply = call.reply();
        reply.append_object_path(kRequest);
        asked = true;
        return true;
    }

    void serve() {
        while (!stop_) {
            bus_.dispatch(10);
            if (!asked || answered || answer_ == Answer::wait)
                continue;
            bus_.emit_signal(kRequest, "org.freedesktop.portal.Request", "Response",
                             [this](DBus::Writer& w) { respond(w); });
            answered = true;
        }
    }

    void respond(DBus::Writer& w) {
        w.append_uint32(answer_ == Answer::choose ? 0 : 1);
        auto results = w.open_array("{sv}");
        auto list = w.sub(results);
        if (answer_ == Answer::choose) {
            auto entry = list.open_dict_entry();
            auto pair = list.sub(entry);
            pair.append_string("uris");
            auto variant = pair.open_variant("as");
            auto value = pair.sub(variant);
            auto array = value.open_array("s");
            auto items = value.sub(array);
            for (const auto& uri : uris_)
                items.append_string(uri);
            value.close_container(array);
            pair.close_container(variant);
            list.close_container(entry);
        }
        w.close_container(results);
    }

    DBus bus_;
    std::atomic<Answer> answer_;
    std::vector<std::string> uris_;
    unsigned owned_ = 0;
    bool usable_ = false;
    std::atomic<bool> stop_{false};
    std::mutex mutex_;
    std::string method_, title_;
    std::vector<std::string> options_;
    std::thread thread_;
};

#define REQUIRE_PORTAL(portal)                                                                     \
    if (!(portal).usable())                                                                        \
    SKIP("needs a session bus without a portal (run under dbus-run-session)")

} // namespace

TEST_CASE("open_url starts xdg-open without the host's library path", "[platform][open-url]") {
    FakeOpener opener;
    ScopedEnv path("PATH", opener.dir.string() + ":/usr/bin:/bin");
    ScopedEnv libraries("LD_LIBRARY_PATH", "/host/bundled/lib");
    // The quoting would show if the URL were ever part of a command line.
    const std::string url = "https://example.com/?a=1&b=$(id)'\"";
    REQUIRE(open_url(url) == OpenUrlResult::opened);
    REQUIRE(opener.wait_for_log() == url + "|unset");
}

TEST_CASE("open_url reports a missing xdg-open", "[platform][open-url]") {
    ScopedEnv path("PATH", "/nonexistent");
    REQUIRE(open_url("https://example.com") == OpenUrlResult::failed);
}

TEST_CASE("reveal starts xdg-open without the host's library path", "[platform][reveal]") {
    FakeOpener opener;
    ScopedEnv path("PATH", opener.dir.string() + ":/usr/bin:/bin");
    ScopedEnv libraries("LD_LIBRARY_PATH", "/host/bundled/lib");
    REQUIRE(reveal_in_file_manager(opener.dir / "xdg-open") ==
            RevealOutcome::opened_containing_folder);
    REQUIRE(opener.wait_for_log() == opener.dir.string() + "|unset");
}

TEST_CASE("open_async asks the portal and posts the choice", "[platform][file-dialog][portal]") {
    FakePortal portal(FakePortal::Answer::choose, {"file:///tmp/a%20b.wav", "file:///tmp/c.wav"});
    REQUIRE_PORTAL(portal);
    RegisteredLoop host;
    MainThreadScope scope;
    int calls = 0;
    bool on_ui = false;
    std::vector<std::string> got;
    FileDialog::OpenRequest request;
    request.title = "Load samples";
    request.multiple = true;
    auto session = FileDialog::open_async(scope, nullptr, request, [&](std::vector<std::string> p) {
        ++calls;
        on_ui = host.loop.on_ui_thread();
        got = std::move(p);
    });
    REQUIRE(calls == 0);
    REQUIRE(host.run_until([&] { return calls > 0; }));
    REQUIRE(calls == 1);
    REQUIRE(on_ui);
    REQUIRE(got == std::vector<std::string>{"/tmp/a b.wav", "/tmp/c.wav"});
    REQUIRE(portal.method() == "OpenFile");
    REQUIRE(portal.title() == "Load samples");
    REQUIRE(portal.options() == std::vector<std::string>{"multiple"});
}

TEST_CASE("open_async asks the portal for a folder", "[platform][file-dialog][portal]") {
    FakePortal portal(FakePortal::Answer::choose, {"file:///tmp/samples"});
    REQUIRE_PORTAL(portal);
    RegisteredLoop host;
    MainThreadScope scope;
    std::optional<std::vector<std::string>> got;
    FileDialog::OpenRequest request;
    request.choose_files = false;
    request.choose_directories = true;
    auto session = FileDialog::open_async(scope, nullptr, request,
                                          [&](std::vector<std::string> p) { got = std::move(p); });
    REQUIRE(host.run_until([&] { return got.has_value(); }));
    REQUIRE(*got == std::vector<std::string>{"/tmp/samples"});
    REQUIRE(portal.options() == std::vector<std::string>{"directory"});
}

TEST_CASE("a dismissed portal dialog answers with nothing", "[platform][file-dialog][portal]") {
    FakePortal portal(FakePortal::Answer::dismiss);
    REQUIRE_PORTAL(portal);
    RegisteredLoop host;
    MainThreadScope scope;
    int calls = 0;
    std::optional<std::string> got{"sentinel"};
    FileDialog::SaveRequest request;
    request.default_name = "take.wav";
    auto session =
        FileDialog::save_async(scope, nullptr, request, [&](std::optional<std::string> p) {
            ++calls;
            got = std::move(p);
        });
    REQUIRE(host.run_until([&] { return calls > 0; }));
    REQUIRE_FALSE(got.has_value());
    REQUIRE(portal.method() == "SaveFile");
    REQUIRE(portal.options() == std::vector<std::string>{"current_name"});
}

TEST_CASE("closing the scope closes the portal's dialog and drops the answer",
          "[platform][file-dialog][portal]") {
    FakePortal portal(FakePortal::Answer::wait);
    REQUIRE_PORTAL(portal);
    RegisteredLoop host;
    int calls = 0;
    {
        MainThreadScope scope;
        auto session = FileDialog::open_async(scope, nullptr, FileDialog::OpenRequest{},
                                              [&](std::vector<std::string>) { ++calls; });
        REQUIRE(host.run_until([&] { return portal.asked.load(); }));
        // The call returned, so the host's loop runs while the dialog is up.
        host.loop.poll_once();
        REQUIRE(calls == 0);
    }
    REQUIRE(portal.closed);
    host.loop.poll_once();
    REQUIRE(calls == 0);
}

TEST_CASE("an answer after the host withdrew its loop never runs on the dialog's thread",
          "[platform][file-dialog][portal]") {
    FakePortal portal(FakePortal::Answer::wait, {"file:///tmp/late.wav"});
    REQUIRE_PORTAL(portal);
    RegisteredLoop host;
    std::atomic<int> calls{0};
    {
        MainThreadScope scope;
        auto session = FileDialog::open_async(scope, nullptr, FileDialog::OpenRequest{},
                                              [&](std::vector<std::string>) { ++calls; });
        REQUIRE(host.run_until([&] { return portal.asked.load(); }));
        host.withdraw();
        portal.answer(FakePortal::Answer::choose);
        REQUIRE(wait_until([&] { return portal.answered.load(); }));
        // The session closes when the answer has arrived and been dropped.
        REQUIRE(wait_until([&] { return !session.open(); }));
        REQUIRE(calls == 0);
    }
    REQUIRE(calls == 0);
}
