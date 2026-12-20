#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tal/bytes.hpp"
#include "tal/executor.hpp"
#include "tal/fs.hpp"
#include "tal/net.hpp"
#include "tal/path.hpp"
#include "tal/port.hpp"
#include "tal/progress.hpp"
#include "tal/stream.hpp"
#include "tal/task.hpp"
#include "tal/trouble.hpp"

#include "elevating.hpp"
#include "framing.hpp"

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

// tal-elevated: the helper of a program with the rights of an administrator (`fs::Elevation`),
// started by it through UAC or pkexec as `tal-elevated --socket PATH --parent PROCESS --token
// TOKEN`. It connects to the program's local socket, refuses a listener that is not the program
// (another process; under pkexec also a socket outside a folder of the person who asked), greets
// with the token, and then does on the disk what the program asks (`elevating`), each request on
// its own, cancelled or held when told, a copy or a move telling how far it came. When the
// connection ends it ends too, so that nothing with those rights outlives the program.

using namespace std::chrono_literals;

using tal::Bytes;
using tal::Path;
using tal::Pending;
using tal::Scope;
using tal::Task;
using tal::Trouble;
using tal::elevating::Sort;

namespace {

// What the program asks for, the requests under way, and what goes back to it.
class Serving : public std::enable_shared_from_this<Serving> {
public:
    Serving(tal::Stream stream, tal::Port<tal::fs::Files> disk) : stream_(std::move(stream)), disk_(std::move(disk)), unframing_("The program", tal::elevating::widest + tal::framing::head) {}

    Serving(const Serving&) = delete;
    Serving& operator=(const Serving&) = delete;

    [[nodiscard]] static Task<void> serve(std::shared_ptr<Serving> self);

    void send(Sort sort, std::uint32_t id, Bytes payload);

private:
    void take(tal::framing::Frame frame);

    [[nodiscard]] static Task<void> answer(std::shared_ptr<Serving> self, Sort sort, std::uint32_t id, tal::elevating::Request request);

    [[nodiscard]] static Task<void> carry_out(std::shared_ptr<Serving> self, Sort sort, std::uint32_t id, tal::elevating::Request request);

    [[nodiscard]] static Task<void> report_progress(std::weak_ptr<Serving> serving, std::uint32_t id, std::shared_ptr<tal::Progress> progress);

    [[nodiscard]] static Task<void> write_out(std::shared_ptr<Serving> self);

    tal::Stream stream_;
    tal::Port<tal::fs::Files> disk_;
    tal::framing::Unframing unframing_;
    std::map<std::uint32_t, Pending<void>> cancels_;
    std::map<std::uint32_t, std::shared_ptr<tal::Pause>> pauses_;
    std::deque<Bytes> outgoing_;
    bool writing_ = false;
    Scope works_;
    Scope writes_;
};

// Reads the program's frames until the connection ends: every request begins at once, beside the
// others. A frame that breaks the protocol ends the connection; with it every request is cancelled.
Task<void> Serving::serve(std::shared_ptr<Serving> self) {
    try {
        for (;;) {
            Task<Bytes> reading = self->stream_.read(std::size_t{1} << 16);
            const Bytes got = co_await std::move(reading);

            if (got.empty()) break;

            self->unframing_.add(got);

            while (std::optional<tal::framing::Frame> one = self->unframing_.next()) self->take(std::move(*one));
        }
    } catch (const Trouble& why) {
        (void)std::fprintf(stderr, "tal-elevated: %s\n", why.what());
    }

    self->works_.cancel();
    self->stream_.close();
}

// Takes the frame `frame`: a request begins (`answer`), a cancel ends one, hold and release pause
// and resume one. Throws `Trouble` malformed for a frame of another sort or a request of a number
// under way.
void Serving::take(tal::framing::Frame frame) {
    const auto sort = static_cast<Sort>(frame.sort);

    if (sort == Sort::cancel) {
        if (const auto found = cancels_.find(frame.id); found != cancels_.end()) found->second.settle();

        return;
    }

    if (sort == Sort::hold || sort == Sort::release) {
        if (const auto found = pauses_.find(frame.id); found != pauses_.end()) {
            if (sort == Sort::hold) found->second->hold();
            else found->second->release();
        }

        return;
    }

    tal::elevating::Request request = tal::elevating::request_of(sort, frame.payload);

    if (cancels_.contains(frame.id)) throw Trouble{tal::Kind::malformed, "The program broke the protocol: a request of a number under way."};

    const auto pause = std::make_shared<tal::Pause>();

    if (request.held) pause->hold();

    cancels_.emplace(frame.id, Pending<void>{});
    pauses_.emplace(frame.id, pause);
    works_.run(answer(shared_from_this(), sort, frame.id, std::move(request)));
}

// Does the request `id` until it is done or cancelled, whichever comes first.
Task<void> Serving::answer(std::shared_ptr<Serving> self, Sort sort, std::uint32_t id, tal::elevating::Request request) {
    const Pending<void> cancelled = self->cancels_.at(id);
    std::vector<Task<void>> racing;

    racing.push_back(carry_out(self, sort, id, std::move(request)));
    racing.push_back(cancelled.task());

    try {
        Task<void> earliest = tal::first(std::move(racing));

        co_await std::move(earliest);
    } catch (const Trouble&) {
    }

    self->cancels_.erase(id);
    self->pauses_.erase(id);
}

// Does the request `id` of `sort` on the disk and answers it: done, its entry, entries or volume,
// or the trouble met. A copy or a move tells how far it came on the way, and rests while held.
Task<void> Serving::carry_out(std::shared_ptr<Serving> self, Sort sort, std::uint32_t id, tal::elevating::Request request) {
    const auto progress = std::make_shared<tal::Progress>();
    const std::shared_ptr<tal::Pause> pause = self->pauses_.at(id);
    const tal::Port<tal::fs::Files>& disk = self->disk_;
    Sort answered = Sort::done;
    Bytes reply;
    Scope telling;

    if (sort == Sort::copy || sort == Sort::move) telling.run(report_progress(self->weak_from_this(), id, progress));

    try {
        switch (sort) {
            case Sort::make: {
                Task<void> making = disk->make(request.first);

                co_await std::move(making);

                break;
            }
            case Sort::move: {
                const tal::fs::Moving how{request.conflict, progress.get(), pause.get()};
                Task<void> moving = disk->move(request.first, request.second, how);

                co_await std::move(moving);

                break;
            }
            case Sort::copy: {
                const tal::fs::Copying how{request.conflict, progress.get(), pause.get()};
                Task<void> copying = disk->copy(request.first, request.second, how);

                co_await std::move(copying);

                break;
            }
            case Sort::remove: {
                const tal::fs::Removing how{false, request.deep};
                Task<void> removing = disk->remove(request.first, how);

                co_await std::move(removing);

                break;
            }
            case Sort::change: {
                Task<void> changing = disk->change(request.first, request.changing);

                co_await std::move(changing);

                break;
            }
            case Sort::link: {
                Task<void> linking = disk->link(request.first, request.second);

                co_await std::move(linking);

                break;
            }
            case Sort::write: {
                Task<void> writing = disk->write(request.first, std::move(request.bytes), request.writing);

                co_await std::move(writing);

                break;
            }
            case Sort::look: {
                Task<std::optional<tal::fs::Entry>> looking = disk->look(request.first);
                const std::optional<tal::fs::Entry> found = co_await std::move(looking);

                answered = Sort::entry;
                reply = tal::elevating::entry_said(found);

                break;
            }
            case Sort::walk: {
                Task<std::vector<tal::fs::Entry>> walking = disk->walk(request.first);
                const std::vector<tal::fs::Entry> found = co_await std::move(walking);

                answered = Sort::entries;
                reply = tal::elevating::entries_said(found);

                break;
            }
            case Sort::measure: {
                Task<tal::fs::Volume> measuring = disk->volume(request.first);
                const tal::fs::Volume found = co_await std::move(measuring);

                answered = Sort::volume;
                reply = tal::elevating::volume_said(found);

                break;
            }
            default: throw Trouble{tal::Kind::malformed, "The program broke the protocol: a request of no name."};
        }
    } catch (const Trouble& why) {
        answered = Sort::failed;
        reply = tal::elevating::failed_with(why);
    }

    // The whole of a copy or a move told before its answer, so that the program counts all of it.
    if ((sort == Sort::copy || sort == Sort::move) && answered == Sort::done) self->send(Sort::progress, id, tal::elevating::advanced(tal::elevating::Advance{progress->done(), progress->total()}));

    self->send(answered, id, std::move(reply));
}

// Tells the program how far the request `id` came, five times a second while it goes.
Task<void> Serving::report_progress(std::weak_ptr<Serving> serving, std::uint32_t id, std::shared_ptr<tal::Progress> progress) {
    tal::elevating::Advance told;

    for (;;) {
        co_await tal::after(200ms);

        const tal::elevating::Advance now{progress->done(), progress->total()};

        if (now.done == told.done && now.total == told.total) continue;

        const std::shared_ptr<Serving> self = serving.lock();

        if (self == nullptr) co_return;

        told = now;
        self->send(Sort::progress, id, tal::elevating::advanced(now));
    }
}

// Puts the frame of `sort` and `id` with `payload` in line to be written.
void Serving::send(Sort sort, std::uint32_t id, Bytes payload) {
    outgoing_.push_back(tal::framing::framed(static_cast<std::uint8_t>(sort), id, payload));

    if (writing_) return;

    writing_ = true;
    writes_.run(write_out(shared_from_this()));
}

// Writes what waits to be sent, in order, until nothing is left; a connection that breaks ends.
Task<void> Serving::write_out(std::shared_ptr<Serving> self) {
    try {
        while (!self->outgoing_.empty()) {
            Bytes next = std::move(self->outgoing_.front());

            self->outgoing_.pop_front();

            Task<void> writing = self->stream_.write(std::move(next));

            co_await std::move(writing);
        }
    } catch (const Trouble&) {
        self->outgoing_.clear();
        self->stream_.close();
    }

    self->writing_ = false;
}

// What the program started us with.
struct Told {
    std::string socket;
    std::uint32_t parent = 0;
    std::string token;
};

// The arguments `--socket PATH --parent PROCESS --token TOKEN`, each once; none for anything else.
std::optional<Told> told_of(int count, char** given) {
    if (count != 7) return std::nullopt;

    Told made;
    bool socket = false;
    bool parent = false;
    bool token = false;

    for (int at = 1; at + 1 < count; at += 2) {
        const std::string_view name{given[at]};
        const std::string value{given[at + 1]};

        if (name == "--socket" && !socket) {
            made.socket = value;
            socket = true;
        } else if (name == "--parent" && !parent) {
            char* end = nullptr;
            const unsigned long long number = std::strtoull(value.c_str(), &end, 10);

            if (value.empty() || end == nullptr || *end != '\0' || number == 0 || number > 0xFFFFFFFFULL) return std::nullopt;

            made.parent = static_cast<std::uint32_t>(number);
            parent = true;
        } else if (name == "--token" && !token) {
            made.token = value;
            token = true;
        } else {
            return std::nullopt;
        }
    }

    if (!socket || !parent || !token || made.socket.empty() || made.token.empty()) return std::nullopt;

    return made;
}

#ifndef _WIN32

// Under pkexec, whether the socket at `where` and its folder belong to the person who asked
// (PKEXEC_UID), the folder closed to everyone else. Elsewhere there is nothing to check.
bool owned_by_asker(const std::string& where) {
    const char* uid = std::getenv("PKEXEC_UID");

    if (uid == nullptr) return true;

    char* end = nullptr;
    const unsigned long asker = std::strtoul(uid, &end, 10);

    if (end == nullptr || *end != '\0') return false;

    const std::size_t slash = where.rfind('/');

    if (slash == std::string::npos || slash == 0) return false;

    struct stat socket {};
    struct stat folder {};

    if (::lstat(where.c_str(), &socket) != 0 || ::lstat(where.substr(0, slash).c_str(), &folder) != 0) return false;

    return socket.st_uid == asker && folder.st_uid == asker && S_ISDIR(folder.st_mode) && (folder.st_mode & 077) == 0;
}

#endif

// Connects to the program, checks it, greets it and serves it until the connection ends.
Task<int> run(Told told) {
#ifndef _WIN32
    if (static_cast<std::uint32_t>(::getppid()) != told.parent) {
        (void)std::fprintf(stderr, "tal-elevated: started by another process than the one named.\n");

        co_return 2;
    }

    if (!owned_by_asker(told.socket)) {
        (void)std::fprintf(stderr, "tal-elevated: the socket is not of the person who asked.\n");

        co_return 2;
    }
#endif

    Task<tal::net::Connection> connecting = tal::net::connect(tal::net::Address::local(Path{told.socket}));
    tal::net::Connection connection = co_await std::move(connecting);

    if (!connection.process || *connection.process != told.parent) {
        (void)std::fprintf(stderr, "tal-elevated: another process than the program listens.\n");
        connection.stream.close();

        co_return 2;
    }

    const auto serving = std::make_shared<Serving>(std::move(connection.stream), tal::Port<tal::fs::Files>{tal::fs::Files::builtin()});
    const tal::elevating::Hello hello{tal::elevating::version, told.token};

    serving->send(Sort::hello, 0, tal::elevating::greeted(hello));

    Task<void> serving_it = Serving::serve(serving);

    co_await std::move(serving_it);

    co_return 0;
}

}

int main(int count, char** given) {
    const std::optional<Told> told = told_of(count, given);

    if (!told) {
        (void)std::fprintf(stderr, "tal-elevated: started by a program of tal with --socket, --parent and --token, not by hand.\n");

        return 2;
    }

    try {
        tal::Loop loop;

        return tal::wait(loop, run(*told));
    } catch (const Trouble& why) {
        (void)std::fprintf(stderr, "tal-elevated: %s\n", why.what());

        return 1;
    }
}
