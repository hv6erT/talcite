#include "tal/elevation.hpp"

#include <algorithm>
#include <chrono>
#include <coroutine>
#include <cstdint>
#include <deque>
#include <exception>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tal/bytes.hpp"
#include "tal/crypto.hpp"
#include "tal/net.hpp"
#include "tal/process.hpp"
#include "tal/progress.hpp"
#include "tal/stream.hpp"
#include "tal/text.hpp"

#include "elevating.hpp"
#include "framing.hpp"
#include "hexing.hpp"
#include "platform/core.hpp"
#include "platform/offload.hpp"

#ifdef _WIN32

#include <windows.h>

#include <objbase.h>
#include <shellapi.h>

#else

#include <unistd.h>

#endif

// The helper with the rights of an administrator: a process of tal-elevated beside the program,
// started with the system's consent (UAC on Windows through ShellExecuteEx "runas", polkit through
// pkexec elsewhere), whose files (`Files`) change what the person's account may not. It speaks the
// protocol of `elevating` over a local socket in a folder of its own that only waits for it: the
// program listens, the helper connects, each checks the other's process (the helper is the one
// started, the program its parent) and the helper greets with the token it was given. Once it is
// connected the folder goes; once the connection ends, so does the helper, so that a program that
// ends or breaks leaves no process with those rights behind. `unlifted` starts the very same
// helper as the person, for the trials.
namespace tal::fs {

namespace {

using elevating::Sort;

using namespace std::chrono_literals;

// What came back for a request: its sort and payload.
struct Reply {
    Sort sort = Sort::done;
    Bytes payload;
};

// The connection with a helper: requests by number, their answers, the progress of each and the
// end of the helper.
class Helper : public std::enable_shared_from_this<Helper> {
public:
    explicit Helper(Stream stream) : stream_(std::move(stream)), unframing_("The helper", elevating::widest + framing::head) {}

    Helper(const Helper&) = delete;
    Helper& operator=(const Helper&) = delete;

    ~Helper() { stream_.close(); }

    void begin() { reads_.run(read_on(shared_from_this())); }

    [[nodiscard]] bool alive() const { return alive_; }

    [[nodiscard]] Task<elevating::Hello> greeted() { return hello_.task(); }

    [[nodiscard]] Task<Reply> asked(Sort sort, Bytes payload, Progress* progress, Pause* pause, bool held);

    [[nodiscard]] Task<void> ended();

    void shut(std::uint64_t file);

    void close() { stream_.close(); }

private:
    struct Waiting {
        Pending<Reply> reply;
        Progress* progress = nullptr;
        std::uint64_t told = 0;
    };

    // Takes back a request whose asker is gone before its answer: the helper is told to cancel it.
    class Withdrawal {
    public:
        Withdrawal(std::weak_ptr<Helper> helper, std::uint32_t id) : helper_(std::move(helper)), id_(id) {}

        Withdrawal(const Withdrawal&) = delete;
        Withdrawal& operator=(const Withdrawal&) = delete;

        ~Withdrawal() {
            if (answered) return;

            if (const std::shared_ptr<Helper> held = helper_.lock()) held->withdraw(id_);
        }

        bool answered = false;

    private:
        std::weak_ptr<Helper> helper_;
        std::uint32_t id_;
    };

    [[nodiscard]] static Task<void> read_on(std::shared_ptr<Helper> self);

    [[nodiscard]] static Task<void> write_out(std::shared_ptr<Helper> self);

    [[nodiscard]] static Task<void> watch_pause(std::weak_ptr<Helper> helper, std::uint32_t id, Pause* pause, bool held);

    void send(Sort sort, std::uint32_t id, Bytes payload);

    void take(framing::Frame frame);

    void withdraw(std::uint32_t id);

    void end_all(const Trouble& why);

    Stream stream_;
    framing::Unframing unframing_;
    Pending<elevating::Hello> hello_;
    std::map<std::uint32_t, Waiting> waiting_;
    std::uint32_t next_ = 1;
    std::deque<Bytes> outgoing_;
    bool writing_ = false;
    bool alive_ = true;
    std::vector<Pending<void>> ends_;
    Scope reads_;
    Scope writes_;
};

// Asks the helper `sort` with `payload` and waits for its answer, its progress told to `progress`
// and the holding of `pause` passed on while it works (it began `held` or not). Gone before the
// answer, the request is cancelled.
Task<Reply> Helper::asked(Sort sort, Bytes payload, Progress* progress, Pause* pause, bool held) {
    if (!alive_) throw Trouble{Kind::broken, "The helper with the rights of an administrator has ended."};

    const std::uint32_t id = next_++;
    Pending<Reply> reply;

    waiting_.emplace(id, Waiting{reply, progress, 0});
    send(sort, id, std::move(payload));

    Withdrawal withdrawal{weak_from_this(), id};
    Scope pausing;

    if (pause != nullptr) pausing.run(watch_pause(weak_from_this(), id, pause, held));

    Task<Reply> waited = reply.task();
    Reply made = co_await std::move(waited);

    withdrawal.answered = true;

    co_return made;
}

// Waits until the helper ends; at once when it has.
Task<void> Helper::ended() {
    if (!alive_) co_return;

    Pending<void> one;

    ends_.push_back(one);

    Task<void> waited = one.task();

    co_await std::move(waited);
}

// Tells the helper to shut the file `file`; nothing waits for its answer.
void Helper::shut(std::uint64_t file) {
    elevating::Request request;

    request.file = file;
    send(Sort::shut, next_++, elevating::asked(Sort::shut, request));
}

// Reads the frames of the helper until the connection ends or breaks, every answer to its request;
// then whatever waits learns that the helper has ended.
Task<void> Helper::read_on(std::shared_ptr<Helper> self) {
    try {
        for (;;) {
            Task<Bytes> reading = self->stream_.read(std::size_t{1} << 16);
            const Bytes got = co_await std::move(reading);

            if (got.empty()) break;

            self->unframing_.add(got);

            while (std::optional<framing::Frame> one = self->unframing_.next()) self->take(std::move(*one));
        }

        self->end_all(Trouble{Kind::broken, "The helper with the rights of an administrator has ended."});
    } catch (const Trouble& why) {
        self->end_all(why);
    }
}

// Writes what waits to be sent, in order, until nothing is left.
Task<void> Helper::write_out(std::shared_ptr<Helper> self) {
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

// Tells the helper to hold the request `id` while `pause` is held, and to go on once it is not,
// until the request is answered; it began `held` or not.
Task<void> Helper::watch_pause(std::weak_ptr<Helper> helper, std::uint32_t id, Pause* pause, bool held) {
    for (;;) {
        if (pause->held() != held) {
            held = !held;

            const std::shared_ptr<Helper> one = helper.lock();

            if (one == nullptr) co_return;

            one->send(held ? Sort::hold : Sort::release, id, {});
        }

        co_await after(100ms);
    }
}

// Puts the frame of `sort` and `id` with `payload` in line to be written.
void Helper::send(Sort sort, std::uint32_t id, Bytes payload) {
    if (!alive_) return;

    outgoing_.push_back(framing::framed(static_cast<std::uint8_t>(sort), id, payload));

    if (writing_) return;

    writing_ = true;
    writes_.run(write_out(shared_from_this()));
}

// Takes the frame `frame` of the helper: its hello, the progress of a request or its answer. An
// answer to a request taken back is dropped, a file it opened shut. Throws `Trouble` malformed for
// a frame the program never asks for.
void Helper::take(framing::Frame frame) {
    const auto sort = static_cast<Sort>(frame.sort);

    if (sort == Sort::hello) {
        hello_.settle(elevating::greeting(frame.payload));

        return;
    }

    const auto found = waiting_.find(frame.id);

    if (sort == Sort::progress) {
        const elevating::Advance advance = elevating::advance_of(frame.payload);

        if (found == waiting_.end() || found->second.progress == nullptr) return;

        Waiting& one = found->second;

        one.progress->expect(advance.total);

        if (advance.done > one.told) one.progress->add(advance.done - one.told);

        one.told = std::max(one.told, advance.done);

        return;
    }

    if (sort != Sort::done && sort != Sort::failed && sort != Sort::entry && sort != Sort::entries && sort != Sort::volume && sort != Sort::opened &&
        sort != Sort::piece && sort != Sort::sized)
        throw Trouble{Kind::malformed, "The helper broke the protocol: an answer of no name."};

    if (found == waiting_.end()) {
        if (sort == Sort::opened) shut(elevating::number_of(frame.payload));

        return;
    }

    Pending<Reply> reply = found->second.reply;

    waiting_.erase(found);
    reply.settle(Reply{sort, std::move(frame.payload)});
}

// Takes back the request `id`: no answer is waited for, and the helper cancels it.
void Helper::withdraw(std::uint32_t id) {
    if (waiting_.erase(id) == 0) return;

    send(Sort::cancel, id, {});
}

// The helper has ended, for `why`: every request still waiting fails with it, and whatever waits
// for the end hears it.
void Helper::end_all(const Trouble& why) {
    alive_ = false;

    std::map<std::uint32_t, Waiting> left = std::move(waiting_);

    waiting_.clear();

    for (auto& [id, one] : left) one.reply.fail(why);

    if (!hello_.settled()) hello_.fail(why);

    std::vector<Pending<void>> told = std::move(ends_);

    ends_.clear();

    for (Pending<void>& one : told) one.settle();

    stream_.close();
}

// The answer `reply` as the sort `wanted`: a failure thrown as its trouble, another sort refused.
void expect(const Reply& reply, Sort wanted) {
    if (reply.sort == Sort::failed) throw elevating::failure(reply.payload);

    if (reply.sort != wanted) throw Trouble{Kind::malformed, "The helper broke the protocol: an answer of another sort."};
}

// A request about the open file `file`.
[[nodiscard]] elevating::Request about(std::uint64_t file) {
    elevating::Request made;

    made.file = file;

    return made;
}

// A file the helper holds open: read and written through it a piece at a time, and shut there once
// it is let go.
class Lent : public Opened {
public:
    Lent(std::shared_ptr<Helper> helper, std::uint64_t file) : helper_(std::move(helper)), file_(file) {}

    ~Lent() override { helper_->shut(file_); }

    // At most `most` bytes from `at`, fewer only at the end.
    [[nodiscard]] Task<Bytes> read(std::uint64_t at, std::size_t most) override {
        return [](std::shared_ptr<Helper> helper, std::uint64_t file, std::uint64_t from, std::size_t left) -> Task<Bytes> {
            Bytes made;

            while (left > 0) {
                elevating::Request request = about(file);

                request.at = from + made.size();
                request.most = std::min(left, elevating::portion);

                const auto wanted = static_cast<std::size_t>(request.most);
                Task<Reply> asking = helper->asked(Sort::read, elevating::asked(Sort::read, request), nullptr, nullptr, false);
                const Reply reply = co_await std::move(asking);

                expect(reply, Sort::piece);

                const Bytes piece = elevating::piece_of(reply.payload);

                made.insert(made.end(), piece.begin(), piece.end());
                left -= std::min(left, piece.size());

                if (piece.size() < wanted) break;
            }

            co_return made;
        }(helper_, file_, at, most);
    }

    // Writes `what` at `at`, or at the end when appending.
    [[nodiscard]] Task<void> write(std::uint64_t at, Bytes what) override {
        return [](std::shared_ptr<Helper> helper, std::uint64_t file, std::uint64_t from, Bytes bytes) -> Task<void> {
            for (std::size_t put = 0; put < bytes.size() || put == 0; put += elevating::portion) {
                const std::size_t much = std::min(bytes.size() - put, elevating::portion);
                elevating::Request request = about(file);

                request.at = from + put;
                request.bytes.assign(bytes.begin() + static_cast<std::ptrdiff_t>(put), bytes.begin() + static_cast<std::ptrdiff_t>(put + much));

                Task<Reply> asking = helper->asked(Sort::fill, elevating::asked(Sort::fill, request), nullptr, nullptr, false);
                const Reply reply = co_await std::move(asking);

                expect(reply, Sort::done);
            }
        }(helper_, file_, at, std::move(what));
    }

    // The size of the file now.
    [[nodiscard]] Task<std::uint64_t> size() override {
        return [](std::shared_ptr<Helper> helper, std::uint64_t file) -> Task<std::uint64_t> {
            Task<Reply> asking = helper->asked(Sort::size, elevating::asked(Sort::size, about(file)), nullptr, nullptr, false);
            const Reply reply = co_await std::move(asking);

            expect(reply, Sort::sized);

            co_return elevating::number_of(reply.payload);
        }(helper_, file_);
    }

    // Waits until what was written is on the medium.
    [[nodiscard]] Task<void> flush() override {
        return [](std::shared_ptr<Helper> helper, std::uint64_t file) -> Task<void> {
            Task<Reply> asking = helper->asked(Sort::flush, elevating::asked(Sort::flush, about(file)), nullptr, nullptr, false);
            const Reply reply = co_await std::move(asking);

            expect(reply, Sort::done);
        }(helper_, file_);
    }

private:
    std::shared_ptr<Helper> helper_;
    std::uint64_t file_;
};

// The files of the helper: what changes the disk is made with its rights, what only reads it goes
// as the person, on the disk of our own process, which reaches what the helper may not (a drive
// mapped by the person, a share mounted for them alone); a look, a walk or a volume refused to the
// person is asked of the helper too. What is thrown away goes to the trash of the person, never of
// the administrator. Each request is put together at once, before anything waits, so that the
// paths it was given by reference may go.
class Lifted : public Files {
public:
    explicit Lifted(std::shared_ptr<Helper> helper) : helper_(std::move(helper)) {}

    [[nodiscard]] std::string_view name() const override { return "elevated"; }

    [[nodiscard]] Task<std::vector<Entry>> list(const Path& folder) override { return own_->list(folder); }

    [[nodiscard]] Listing listing(const Path& folder, std::size_t most) override { return own_->listing(folder, most); }

    [[nodiscard]] Task<std::vector<Entry>> walk(const Path& folder) override { return walked(own_, helper_, folder); }

    [[nodiscard]] Task<std::optional<Entry>> look(const Path& one) override { return looked(own_, helper_, one); }

    [[nodiscard]] Task<std::optional<Bytes>> read(const Path& file, Range part) override { return own_->read(file, part); }

    [[nodiscard]] Task<void> write(const Path& file, Bytes what, Writing how) override {
        if (what.size() > elevating::widest - 4096)
            return refused<void>(Trouble{Kind::unsupported, "Too much to write at once through the helper with the rights of an administrator.", file.text()});

        elevating::Request request = single(file);

        request.writing = how;
        request.bytes = std::move(what);

        return done(helper_, Sort::write, std::move(request), nullptr, nullptr);
    }

    [[nodiscard]] Task<File> open(const Path& file, Mode how) override {
        if (how == Mode::read) return own_->open(file, how);

        elevating::Request request = single(file);

        request.mode = how;

        return opened(helper_, std::move(request));
    }

    [[nodiscard]] Task<void> make(const Path& folder) override { return done(helper_, Sort::make, single(folder), nullptr, nullptr); }

    [[nodiscard]] Task<void> move(const Path& from, const Path& to, Moving how) override {
        elevating::Request request = single(from);

        request.second = to;
        request.conflict = how.conflict;

        return done(helper_, Sort::move, std::move(request), how.progress, how.pause);
    }

    [[nodiscard]] Task<void> copy(const Path& from, const Path& to, Copying how) override {
        elevating::Request request = single(from);

        request.second = to;
        request.conflict = how.conflict;

        return done(helper_, Sort::copy, std::move(request), how.progress, how.pause);
    }

    [[nodiscard]] Task<void> remove(const Path& what, Removing how) override {
        if (how.trash) return thrown_off(helper_, what);

        elevating::Request request = single(what);

        request.deep = how.deep;

        return done(helper_, Sort::remove, std::move(request), nullptr, nullptr);
    }

    [[nodiscard]] Task<Trashed> trash(const Path& what) override { return thrown(helper_, what); }

    [[nodiscard]] Task<void> restore(const Trashed& one, Conflict how) override { return given_back(helper_, one, how); }

    [[nodiscard]] Task<std::vector<Binned>> binned() override { return own_->binned(); }

    [[nodiscard]] Task<void> erase(const Trashed& one) override { return erased(helper_, one); }

    [[nodiscard]] Task<Watch> watch_trash() override { return own_->watch_trash(); }

    [[nodiscard]] Task<void> change(const Path& what, Changing how) override {
        elevating::Request request = single(what);

        request.changing = how;

        return done(helper_, Sort::change, std::move(request), nullptr, nullptr);
    }

    [[nodiscard]] Task<void> link(const Path& where, const Path& onto) override {
        elevating::Request request = single(where);

        request.second = onto;

        return done(helper_, Sort::link, std::move(request), nullptr, nullptr);
    }

    [[nodiscard]] Task<Path> canonical(const Path& one) override { return own_->canonical(one); }

    [[nodiscard]] Task<Volume> volume(const Path& one) override { return measured(own_, helper_, one); }

    [[nodiscard]] Task<std::vector<Volume>> volumes() override { return own_->volumes(); }

    [[nodiscard]] Task<std::optional<Path>> known(Known which) override { return own_->known(which); }

    [[nodiscard]] Task<Watch> watch(const Path& folder, bool deep) override { return own_->watch(folder, deep); }

private:
    // A request about `one` alone.
    [[nodiscard]] static elevating::Request single(const Path& one) {
        elevating::Request made;

        made.first = one;

        return made;
    }

    // The request `sort` of `request` to `helper`, done or thrown as its trouble.
    [[nodiscard]] static Task<void> done(std::shared_ptr<Helper> helper, Sort sort, elevating::Request request, Progress* progress, Pause* pause) {
        request.held = pause != nullptr && pause->held();

        Task<Reply> asking = helper->asked(sort, elevating::asked(sort, request), progress, pause, request.held);
        const Reply reply = co_await std::move(asking);

        expect(reply, Sort::done);
    }

    // The file `request` asks for, opened by the helper.
    [[nodiscard]] static Task<File> opened(std::shared_ptr<Helper> helper, elevating::Request request) {
        Task<Reply> asking = helper->asked(Sort::open, elevating::asked(Sort::open, request), nullptr, nullptr, false);
        const Reply reply = co_await std::move(asking);

        expect(reply, Sort::opened);

        co_return File{std::make_shared<Lent>(std::move(helper), elevating::number_of(reply.payload))};
    }

    // The entry at `one` as the person sees it, else as the helper does, or none.
    [[nodiscard]] static Task<std::optional<Entry>> looked(Port<Files> own, std::shared_ptr<Helper> helper, Path one) {
        try {
            Task<std::optional<Entry>> looking = own->look(one);

            if (std::optional<Entry> found = co_await std::move(looking)) co_return found;
        } catch (const Trouble& why) {
            if (why.kind() != Kind::denied) throw;
        }

        Task<Reply> asking = helper->asked(Sort::look, elevating::asked(Sort::look, single(one)), nullptr, nullptr, false);
        const Reply reply = co_await std::move(asking);

        expect(reply, Sort::entry);

        co_return elevating::entry_of(reply.payload);
    }

    // Every entry below `folder`, walked by the person, or by the helper where they are refused.
    [[nodiscard]] static Task<std::vector<Entry>> walked(Port<Files> own, std::shared_ptr<Helper> helper, Path folder) {
        try {
            Task<std::vector<Entry>> walking = own->walk(folder);

            co_return co_await std::move(walking);
        } catch (const Trouble& why) {
            if (why.kind() != Kind::denied) throw;
        }

        Task<Reply> asking = helper->asked(Sort::walk, elevating::asked(Sort::walk, single(folder)), nullptr, nullptr, false);
        const Reply reply = co_await std::move(asking);

        expect(reply, Sort::entries);

        co_return elevating::entries_of(reply.payload);
    }

    // The volume `one` lies on, measured by the person, or by the helper where they are refused.
    [[nodiscard]] static Task<Volume> measured(Port<Files> own, std::shared_ptr<Helper> helper, Path one) {
        try {
            Task<Volume> measuring = own->volume(one);

            co_return co_await std::move(measuring);
        } catch (const Trouble& why) {
            if (why.kind() != Kind::denied) throw;
        }

        Task<Reply> asking = helper->asked(Sort::measure, elevating::asked(Sort::measure, single(one)), nullptr, nullptr, false);
        const Reply reply = co_await std::move(asking);

        expect(reply, Sort::volume);

        co_return elevating::volume_of(reply.payload);
    }

#ifdef _WIN32

    // Throws `what` into the recycle bin of the person through the helper, telling where it went;
    // it refuses as unsupported when it runs as another person, whose bin is another.
    [[nodiscard]] static Task<Trashed> thrown(std::shared_ptr<Helper> helper, Path what) {
        Task<Reply> asking = helper->asked(Sort::trash, elevating::asked(Sort::trash, single(what)), nullptr, nullptr, false);
        const Reply reply = co_await std::move(asking);

        expect(reply, Sort::entry);

        const std::optional<Entry> kept = elevating::entry_of(reply.payload);

        co_return Trashed{std::move(what), kept ? kept->where : Path{}};
    }

#else

    // Throws `what` into the trash of the person: the record is theirs, made by our own process,
    // and the helper moves the entry into the room it made. Where the person may make no trash on
    // the medium, it goes to their home trash.
    [[nodiscard]] static Task<Trashed> thrown(std::shared_ptr<Helper> helper, Path what) {
        const Path kept = co_await platform::offloaded([what] {
            const platform::path where = platform::core::native(what);

            try {
                return platform::core::told(platform::core::reserved_in_trash_at(where, false));
            } catch (const Trouble&) {
                return platform::core::told(platform::core::reserved_in_trash_at(where, true));
            }
        });

        std::exception_ptr failed;

        try {
            elevating::Request request = single(what);

            request.second = kept;

            Task<void> moving = done(std::move(helper), Sort::move, std::move(request), nullptr, nullptr);

            co_await std::move(moving);
        } catch (const Trouble&) {
            failed = std::current_exception();
        }

        if (failed) {
            co_await platform::offloaded([kept] { platform::core::forget_trashed_at(platform::core::native(kept)); });
            std::rethrow_exception(failed);
        }

        co_return Trashed{std::move(what), kept};
    }

#endif

    // Throws `what` into the trash (`thrown`), telling nothing.
    [[nodiscard]] static Task<void> thrown_off(std::shared_ptr<Helper> helper, Path what) {
        Task<Trashed> throwing = thrown(std::move(helper), std::move(what));

        (void)co_await std::move(throwing);
    }

    // Moves `one` out of the trash to where it was by the rule `how`, then takes its record away
    // when it went.
    [[nodiscard]] static Task<void> given_back(std::shared_ptr<Helper> helper, Trashed one, Conflict how) {
        if (one.kept.empty()) throw Trouble{Kind::unsupported, "The trash did not say where it keeps this.", one.from.text()};

        elevating::Request request = single(one.kept);

        request.second = one.from;
        request.conflict = how;

        Task<void> moving = done(std::move(helper), Sort::move, std::move(request), nullptr, nullptr);

        co_await std::move(moving);
        co_await platform::offloaded([kept = one.kept] {
            const platform::path where = platform::core::native(kept);

            if (platform::core::kind_at(where) == platform::Kind::none) platform::core::forget_trashed_at(where);
        });
    }

    // Removes `one` of the trash for good, then its record.
    [[nodiscard]] static Task<void> erased(std::shared_ptr<Helper> helper, Trashed one) {
        if (one.kept.empty()) throw Trouble{Kind::unsupported, "The trash did not say where it keeps this.", one.from.text()};

        elevating::Request request = single(one.kept);

        request.deep = true;

        Task<void> removing = done(std::move(helper), Sort::remove, std::move(request), nullptr, nullptr);

        co_await std::move(removing);
        co_await platform::offloaded([kept = one.kept] { platform::core::forget_trashed_at(platform::core::native(kept)); });
    }

    // `why` as the failure of a task giving `T`.
    template <typename T>
    [[nodiscard]] static Task<T> refused(Trouble why) {
        co_await std::suspend_never{};

        throw why;
    }

    std::shared_ptr<Helper> helper_;
    Port<Files> own_{Files::builtin()};
};

// The bytes of `much` random bytes in small hexadecimal digits.
[[nodiscard]] std::string random_hex(std::size_t much) {
    const Bytes drawn = crypto::random(much);
    std::string made;

    for (const std::byte one : drawn) {
        made += hex::lower[std::to_integer<unsigned>(one) >> 4U];
        made += hex::lower[std::to_integer<unsigned>(one) & 15U];
    }

    return made;
}

// Our own process.
[[nodiscard]] std::uint32_t own_process() {
#ifdef _WIN32
    return static_cast<std::uint32_t>(GetCurrentProcessId());
#else
    return static_cast<std::uint32_t>(::getpid());
#endif
}

// Whether our process has the rights of an administrator already: an elevated token on Windows,
// root elsewhere.
[[nodiscard]] bool lifted_already() {
#ifdef _WIN32
    HANDLE token = nullptr;

    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) == 0) return false;

    TOKEN_ELEVATION told{};
    DWORD much = 0;
    const bool made = GetTokenInformation(token, TokenElevation, &told, sizeof told, &much) != 0 && told.TokenIsElevated != 0;

    CloseHandle(token);

    return made;
#else
    return ::geteuid() == 0;
#endif
}

// pkexec, where the system keeps it; empty when it has none.
[[nodiscard]] Path pkexec_path() {
#ifdef _WIN32
    return {};
#else
    for (const char* one : {"/usr/bin/pkexec", "/bin/pkexec", "/usr/local/bin/pkexec"})
        if (::access(one, X_OK) == 0) return Path{one};

    return {};
#endif
}

// A started helper not connected yet: its process, and whether it has ended already (with what it
// said on its errors).
struct Launched {
    std::uint32_t process = 0;
    Process started;
    std::shared_ptr<bool> gone = std::make_shared<bool>(false);
    std::shared_ptr<Bytes> said = std::make_shared<Bytes>();
#ifdef _WIN32
    std::shared_ptr<void> handle;
#endif

    // Whether the process has ended.
    [[nodiscard]] bool ended() const {
#ifdef _WIN32
        if (handle != nullptr) return WaitForSingleObject(handle.get(), 0) == WAIT_OBJECT_0;
#endif
        return *gone;
    }
};

// Marks `gone` once `started` ends, keeping what it said on its errors in `said`.
[[nodiscard]] Task<void> heed_end(Process started, std::shared_ptr<bool> gone, std::shared_ptr<Bytes> said) {
    try {
        Task<Bytes> draining = drained(started.errors());
        Bytes errors = co_await std::move(draining);

        *said = std::move(errors);

        Task<Exit> ending = started.ended();

        (void)co_await std::move(ending);
    } catch (const Trouble&) {
    }

    *gone = true;
}

// Accepts the first connection of `listener` into `into`.
[[nodiscard]] Task<void> accept_into(net::Listener listener, std::shared_ptr<std::optional<net::Connection>> into) {
    Task<net::Connection> accepting = listener.accepted();

    *into = co_await std::move(accepting);
}

#ifdef _WIN32

// The arguments `arguments` as one line of Windows, each in quotes (none holds one).
[[nodiscard]] std::wstring line_of(const std::vector<std::string>& arguments) {
    std::wstring made;

    for (const std::string& one : arguments) {
        if (!made.empty()) made += L' ';

        made += L'"' + text::wide(one) + L'"';
    }

    return made;
}

// Starts `program` with `arguments` through ShellExecuteEx "runas", which asks the person in the
// window of UAC; its process. Refused there, the trouble is of the kind refused.
[[nodiscard]] std::shared_ptr<void> lifted_by_windows(const Path& program, const std::vector<std::string>& arguments) {
    const HRESULT began = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const std::wstring file = text::wide(program.system_text());
    const std::wstring parameters = line_of(arguments);
    SHELLEXECUTEINFOW asking{};

    asking.cbSize = sizeof asking;
    asking.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    asking.lpVerb = L"runas";
    asking.lpFile = file.c_str();
    asking.lpParameters = parameters.c_str();
    asking.nShow = SW_HIDE;

    const BOOL done = ShellExecuteExW(&asking);
    const DWORD why = done == FALSE ? GetLastError() : ERROR_SUCCESS;

    if (SUCCEEDED(began)) CoUninitialize();

    if (done == FALSE && why == ERROR_CANCELLED) throw Trouble{Kind::refused, "The rights of an administrator were refused.", program.text(), static_cast<int>(why)};

    if (done == FALSE || asking.hProcess == nullptr) throw Trouble{Kind::other, "The helper with the rights of an administrator did not start.", program.text(), static_cast<int>(why)};

    return std::shared_ptr<void>{asking.hProcess, [](void* one) { CloseHandle(one); }};
}

#endif

// The elevation of the system (`lifting`), or the same helper started as the person (for trials).
class Elevating : public Elevation {
public:
    explicit Elevating(bool lifting) : lifting_(lifting) {}

    Elevating(const Elevating&) = delete;
    Elevating& operator=(const Elevating&) = delete;

    ~Elevating() override { end(); }

    [[nodiscard]] std::string_view name() const override { return lifting_ ? "system" : "unlifted"; }

    [[nodiscard]] bool available() const override;

    [[nodiscard]] bool running() const override { return helper_ != nullptr && helper_->alive(); }

    [[nodiscard]] Task<Port<Files>> files() override;

    [[nodiscard]] Task<void> ended() override;

    void end() override;

private:
    [[nodiscard]] Task<std::shared_ptr<Helper>> started();

    [[nodiscard]] Task<Launched> launched(Path program, std::vector<std::string> arguments);

    bool lifting_;
    std::shared_ptr<Helper> helper_;
    std::shared_ptr<Files> files_;
    bool starting_ = false;
    std::vector<Pending<Port<Files>>> waiting_;
    Scope heeding_;
};

// Whether a helper can be had: tal-elevated beside the program and, to lift, our process not lifted
// already and (beside Windows) pkexec.
bool Elevating::available() const {
    const Path program = beside_us(elevating::program);

    if (program.empty()) return false;

#ifdef _WIN32
    if (GetFileAttributesW(text::wide(program.system_text()).c_str()) == INVALID_FILE_ATTRIBUTES) return false;
#else
    if (::access(program.system_text().c_str(), X_OK) != 0) return false;
#endif

    if (!lifting_) return true;

    if (lifted_already()) return false;

#ifdef _WIN32
    return true;
#else
    return !pkexec_path().empty();
#endif
}

// The files of the helper: the running one's, or of one started now with the system's consent (a
// second asker while it starts waits for the same). Refused by the person, the trouble is of the
// kind refused; with no way to start it, unsupported.
Task<Port<Files>> Elevating::files() {
    if (running()) co_return Port<Files>{files_};

    if (starting_) {
        Pending<Port<Files>> one;

        waiting_.push_back(one);

        Task<Port<Files>> waited = one.task();

        co_return co_await std::move(waited);
    }

    if (!available()) throw Trouble{Kind::unsupported, "There is no helper with the rights of an administrator here."};

    starting_ = true;

    std::exception_ptr failed;

    try {
        Task<std::shared_ptr<Helper>> starting = started();

        helper_ = co_await std::move(starting);
        files_ = std::make_shared<Lifted>(helper_);
    } catch (...) {
        failed = std::current_exception();
    }

    starting_ = false;

    std::vector<Pending<Port<Files>>> told = std::move(waiting_);

    waiting_.clear();

    for (Pending<Port<Files>>& one : told) {
        if (failed) one.fail(failed);
        else one.settle(Port<Files>{files_});
    }

    if (failed) std::rethrow_exception(failed);

    co_return Port<Files>{files_};
}

// Waits until the running helper ends; at once when none runs.
Task<void> Elevating::ended() {
    if (helper_ == nullptr) co_return;

    Task<void> waited = helper_->ended();

    co_await std::move(waited);
}

// Ends the running helper.
void Elevating::end() {
    if (helper_ != nullptr) helper_->close();
}

// A helper started, connected and greeted: a folder of its own with a local socket that only our
// user may reach, the helper started with its path, our process and a token, then its connection
// taken once its process is the one started, and its hello once it has our token. A helper that
// ends before it connects refused it (polkit tells why on its errors); one that answers otherwise
// breaks the protocol.
Task<std::shared_ptr<Helper>> Elevating::started() {
    const Port<Files> disk{Files::builtin()};
    Task<std::optional<Path>> finding = disk->known(Known::temp);
    const std::optional<Path> temp = co_await std::move(finding);

    if (!temp) throw Trouble{Kind::missing, "There is no folder for the helper's socket."};

    const Path folder = *temp / ("tal-elevation-" + random_hex(8));
    Task<void> making = disk->make(folder);

    co_await std::move(making);

    std::shared_ptr<Helper> made;
    std::exception_ptr failed;

    try {
#ifndef _WIN32
        Changing owned;

        owned.rights = std::uint16_t{0700};

        Task<void> owning = disk->change(folder, owned);

        co_await std::move(owning);
#endif

        const Path place = folder / "socket";
        Task<net::Listener> opening = net::Listener::opened(net::Address::local(place), 1);
        net::Listener listener = co_await std::move(opening);
        const std::string token = random_hex(32);
        std::vector<std::string> arguments{"--socket", place.system_text(), "--parent", std::to_string(own_process()), "--token", token};
        Task<Launched> launching = launched(beside_us(elevating::program), std::move(arguments));
        const Launched helper = co_await std::move(launching);
        const auto came = std::make_shared<std::optional<net::Connection>>();
        Scope accepting;

        accepting.run(accept_into(listener, came));

        while (!came->has_value()) {
            if (helper.ended()) {
                const std::string said = text::of(*helper.said);

                if (said.find("No authentication agent") != std::string::npos) throw Trouble{Kind::unsupported, "No agent of polkit asks for the rights of an administrator here."};

                throw Trouble{Kind::refused, "The rights of an administrator were refused."};
            }

            co_await after(50ms);
        }

        listener.close();

        net::Connection connection = std::move(**came);

        if (!connection.process || *connection.process != helper.process) {
            connection.stream.close();

            throw Trouble{Kind::refused, "Another process than the helper connected to its socket."};
        }

        made = std::make_shared<Helper>(std::move(connection.stream));
        made->begin();

        Task<elevating::Hello> greeting = made->greeted();
        const elevating::Hello hello = co_await std::move(greeting);

        if (hello.version != elevating::version || hello.token != token) {
            made->close();

            throw Trouble{Kind::malformed, "The helper broke the protocol: a hello of another version or token."};
        }
    } catch (...) {
        failed = std::current_exception();
    }

    try {
        Task<void> removing = disk->remove(folder, Removing{false, true});

        co_await std::move(removing);
    } catch (const Trouble&) {
    }

    if (failed) std::rethrow_exception(failed);

    co_return made;
}

// Starts tal-elevated `program` with `arguments`: on Windows lifted through UAC, elsewhere lifted
// through pkexec, or as the person when not lifting.
Task<Launched> Elevating::launched(Path program, std::vector<std::string> arguments) {
    Launched made;

#ifdef _WIN32
    if (lifting_) {
        made.handle = co_await platform::offloaded([program, arguments] { return lifted_by_windows(program, arguments); });
        made.process = static_cast<std::uint32_t>(GetProcessId(made.handle.get()));

        co_return made;
    }
#endif

    Command command;

    if (lifting_) {
        command.program = pkexec_path();
        command.arguments.push_back(program.system_text());
    } else {
        command.program = program;
    }

    command.arguments.insert(command.arguments.end(), arguments.begin(), arguments.end());

    const Port<Processes> processes{Processes::builtin()};
    Task<Process> starting = processes->start(std::move(command));

    made.started = co_await std::move(starting);
    made.process = static_cast<std::uint32_t>(made.started.id());
    heeding_.run(heed_end(made.started, made.gone, made.said));

    co_return made;
}

}

// The elevation of the system: UAC on Windows, polkit (pkexec) elsewhere.
std::shared_ptr<Elevation> Elevation::builtin() { return std::make_shared<Elevating>(true); }

// The same helper started as the person, without asking for rights: for trials of the protocol.
std::shared_ptr<Elevation> Elevation::unlifted() { return std::make_shared<Elevating>(false); }

// An elevation for trials whose files are `lent`.
ScriptedElevation::ScriptedElevation(std::shared_ptr<Files> lent) : given(std::move(lent)) {}

// The files given, the start counted; refused as `refusal` says, or unsupported when not possible.
Task<Port<Files>> ScriptedElevation::files() {
    if (running_) co_return Port<Files>{given};

    if (!possible) throw Trouble{Kind::unsupported, "There is no helper with the rights of an administrator here."};

    if (refusal) throw *refusal;

    ++started;
    running_ = true;

    co_return Port<Files>{given};
}

// Waits until `end` is called; at once when nothing runs.
Task<void> ScriptedElevation::ended() {
    if (!running_) co_return;

    Pending<void> one;

    ends_.push_back(one);

    Task<void> waited = one.task();

    co_await std::move(waited);
}

// Ends the helper: whatever waits for its end hears it.
void ScriptedElevation::end() {
    running_ = false;

    std::vector<Pending<void>> told = std::move(ends_);

    ends_.clear();

    for (Pending<void>& one : told) one.settle();
}

}
