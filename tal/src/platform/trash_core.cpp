#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <map>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "core.hpp"
#include "../looped.hpp"

#ifdef _WIN32

#include <windows.h>

#include <sddl.h>
#include <shobjidl.h>

#else

#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#endif

// The trash of the system. Windows has its recycle bin behind the shell. Linux and the other
// desktops of freedesktop.org have the Trash specification: a folder `files` with what was thrown
// away and a folder `info` with a `.trashinfo` for each, telling where it was and when; the trash
// of the home folder for what lies on the medium of the home folder, and a trash at the top of any
// other medium (`.Trash/$uid` when the administrator made it, `.Trash-$uid` otherwise), so that
// throwing away is a rename and never a copy.

namespace tal::platform::core {

#ifdef _WIN32

namespace {

// A COM object held: released when the holder goes.
template <typename T>
class Held {
public:
    Held() = default;

    ~Held() {
        if (held_ != nullptr) held_->Release();
    }

    Held(const Held&) = delete;
    Held& operator=(const Held&) = delete;

    // Where a call that makes the object puts it.
    [[nodiscard]] T** put() { return &held_; }

    // The object.
    T* operator->() const { return held_; }

    // The object, to pass on.
    [[nodiscard]] T* get() const { return held_; }

private:
    T* held_ = nullptr;
};

// A single-threaded COM apartment of this thread while it lives, unless the thread had one of the
// other kind already, which serves as well.
class Apartment {
public:
    Apartment() : made_(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)) {}

    ~Apartment() {
        if (SUCCEEDED(made_)) CoUninitialize();
    }

    Apartment(const Apartment&) = delete;
    Apartment& operator=(const Apartment&) = delete;

    // Whether the thread has an apartment to work in.
    [[nodiscard]] bool held() const { return SUCCEEDED(made_) || made_ == RPC_E_CHANGED_MODE; }

    // Why it has none.
    [[nodiscard]] HRESULT trouble() const { return made_; }

private:
    HRESULT made_;
};

// The watcher of a deletion into the recycle bin. Before each item goes the shell says whether it
// goes to the bin (`TSF_DELETE_RECYCLE_IF_POSSIBLE`); an item it would destroy instead stops the
// whole operation there, before anything is gone, and the watcher remembers the refusal. After an
// item the first failure is kept. It lives on the stack, so counting its references does nothing.
class Binning final : public IFileOperationProgressSink {
public:
    bool refused = false;
    HRESULT failed = S_OK;
    std::wstring kept;

    // The watcher as the interfaces it has.
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID asked, void** out) override {
        if (asked == IID_IUnknown || asked == __uuidof(IFileOperationProgressSink)) {
            *out = static_cast<IFileOperationProgressSink*>(this);

            return S_OK;
        }

        *out = nullptr;

        return E_NOINTERFACE;
    }

    // A reference more, uncounted.
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }

    // A reference less, uncounted.
    ULONG STDMETHODCALLTYPE Release() override { return 1; }

    // The item `item` about to be deleted as `flags` say: on to the bin, or the operation stopped.
    HRESULT STDMETHODCALLTYPE PreDeleteItem(DWORD flags, IShellItem* item) override {
        (void)item;

        if ((flags & TSF_DELETE_RECYCLE_IF_POSSIBLE) != 0) return S_OK;

        refused = true;

        return HRESULT_FROM_WIN32(ERROR_CANCELLED);
    }

    // The item deleted, or not, as `result` says; the first failure is kept, and so is where the
    // first item went in the bin (`made`), which is the entry itself.
    HRESULT STDMETHODCALLTYPE PostDeleteItem(DWORD flags, IShellItem* item, HRESULT result, IShellItem* made) override {
        (void)flags;
        (void)item;

        if (FAILED(result) && SUCCEEDED(failed)) failed = result;

        PWSTR named = nullptr;

        if (SUCCEEDED(result) && made != nullptr && kept.empty() && SUCCEEDED(made->GetDisplayName(SIGDN_FILESYSPATH, &named))) {
            kept = named;
            CoTaskMemFree(named);
        }

        return S_OK;
    }

    // The start of the operation, which the watcher lets be.
    HRESULT STDMETHODCALLTYPE StartOperations() override { return S_OK; }

    // The end of the operation, which the caller hears of itself.
    HRESULT STDMETHODCALLTYPE FinishOperations(HRESULT result) override {
        (void)result;

        return S_OK;
    }

    // A renaming, which a deletion does not do.
    HRESULT STDMETHODCALLTYPE PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }

    // A renaming done, which a deletion does not do.
    HRESULT STDMETHODCALLTYPE PostRenameItem(DWORD, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }

    // A move, which a deletion does not do.
    HRESULT STDMETHODCALLTYPE PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }

    // A move done, which a deletion does not do.
    HRESULT STDMETHODCALLTYPE PostMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }

    // A copy, which a deletion does not do.
    HRESULT STDMETHODCALLTYPE PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }

    // A copy done, which a deletion does not do.
    HRESULT STDMETHODCALLTYPE PostCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }

    // A new item, which a deletion does not make.
    HRESULT STDMETHODCALLTYPE PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }

    // A new item made, which a deletion does not make.
    HRESULT STDMETHODCALLTYPE PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem*) override { return S_OK; }

    // The progress, which nobody shows.
    HRESULT STDMETHODCALLTYPE UpdateProgress(UINT, UINT) override { return S_OK; }

    // The timer of the progress, which nobody shows.
    HRESULT STDMETHODCALLTYPE ResetTimer() override { return S_OK; }

    // The timer of the progress paused, which nobody shows.
    HRESULT STDMETHODCALLTYPE PauseTimer() override { return S_OK; }

    // The timer of the progress going on, which nobody shows.
    HRESULT STDMETHODCALLTYPE ResumeTimer() override { return S_OK; }
};

// The code of a failure of COM, as an error of the system.
std::error_code failure_of(HRESULT result) { return std::error_code{static_cast<int>(result), std::system_category()}; }

}

// Throws the entry into the recycle bin through the shell, without asking and without a window,
// and only into the bin: where the shell would destroy the entry or anything in it (a share, an
// entry too large for the bin), nothing is deleted and the refusal is a `Trouble` of the kind
// `unsupported`. The shell takes no \\?\ form, so the path goes as it is, with the system's
// separators. It gives where the bin keeps the entry ($R… in $Recycle.Bin), or nothing when the
// shell did not say.
path trashed_at(const path& where) {
    TAL_OFF_LOOP("trashed_at");

    const Apartment apartment;

    if (!apartment.held()) throw ::tal::Trouble{failure_of(apartment.trouble()), "Cannot reach the recycle bin.", core::told(where).text()};

    path named = where;

    named.make_preferred();

    Held<IShellItem> item;
    HRESULT result = SHCreateItemFromParsingName(named.c_str(), nullptr, IID_PPV_ARGS(item.put()));

    if (FAILED(result)) throw ::tal::Trouble{failure_of(result), "Cannot move it to the recycle bin.", core::told(where).text()};

    Held<IFileOperation> operation;

    result = CoCreateInstance(__uuidof(FileOperation), nullptr, CLSCTX_ALL, IID_PPV_ARGS(operation.put()));

    if (FAILED(result)) throw ::tal::Trouble{failure_of(result), "Cannot reach the recycle bin.", core::told(where).text()};

    Binning watcher;
    DWORD cookie = 0;

    result = operation->SetOperationFlags(FOFX_RECYCLEONDELETE | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI | FOFX_EARLYFAILURE);

    if (SUCCEEDED(result)) result = operation->Advise(&watcher, &cookie);

    if (FAILED(result)) throw ::tal::Trouble{failure_of(result), "Cannot move it to the recycle bin.", core::told(where).text()};

    result = operation->DeleteItem(item.get(), nullptr);

    if (SUCCEEDED(result)) result = operation->PerformOperations();

    BOOL aborted = FALSE;

    (void)operation->GetAnyOperationsAborted(&aborted);
    (void)operation->Unadvise(cookie);

    if (watcher.refused) throw ::tal::Trouble{::tal::Kind::unsupported, "There is no recycle bin here.", core::told(where).text()};

    if (SUCCEEDED(result) && FAILED(watcher.failed)) result = watcher.failed;

    if (SUCCEEDED(result) && aborted != FALSE) result = HRESULT_FROM_WIN32(ERROR_CANCELLED);

    if (FAILED(result)) throw ::tal::Trouble{failure_of(result), "Cannot move it to the recycle bin.", core::told(where).text()};

    return path{watcher.kept};
}

// Forgets an entry given back from the recycle bin or removed from it, `kept` being its $R… there:
// the bin's record of it, the $I… beside it of the same tail, goes. One already gone is no trouble.
void forget_trashed_at(const path& kept) {
    TAL_OFF_LOOP("forget_trashed_at");

    std::wstring named = kept.filename().native();

    if (named.size() < 2 || named.rfind(L"$R", 0) != 0) return;

    named[1] = L'I';

    (void)DeleteFileW(longly(kept.parent_path() / named).c_str());
}

namespace {

// The number of `width` bytes at `at`, the lowest first, as Windows writes them.
[[nodiscard]] std::uint64_t little(const Bytes& from, std::size_t at, std::size_t width) {
    std::uint64_t made = 0;

    for (std::size_t one = 0; one < width; ++one) made |= static_cast<std::uint64_t>(from[at + one]) << (8 * one);

    return made;
}

// The security identifier of the user the program runs as, written as S-1-5-…, whose folder in
// each $Recycle.Bin is the user's own bin; empty when the system does not tell.
[[nodiscard]] std::wstring own_sid() {
    HANDLE token = nullptr;

    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) == FALSE) return {};

    DWORD needed = 0;

    (void)GetTokenInformation(token, TokenUser, nullptr, 0, &needed);

    std::vector<std::byte> held(needed);
    std::wstring made;

    if (needed != 0 && GetTokenInformation(token, TokenUser, held.data(), needed, &needed) != FALSE) {
        LPWSTR written = nullptr;

        if (ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(held.data())->User.Sid, &written) != FALSE) {
            made = written;
            LocalFree(written);
        }
    }

    CloseHandle(token);

    return made;
}

// The entry of the bin its record `record` ($I…) tells of: where it was, when it was thrown away
// and how large it is (a folder with all it holds), the entry itself being the $R… of the same
// tail. The record has a version: 1 (Vista to 8.1) with the path in 260 characters, 2 (10 and
// later) with the path's length before it. None for a record of another shape.
[[nodiscard]] std::optional<Thrown> recorded(const path& record) {
    const Bytes told = read_whole(record);

    if (told.size() < 24) return std::nullopt;

    const std::uint64_t version = little(told, 0, 8);
    std::size_t at = 0;
    std::size_t many = 0;

    if (version == 1) {
        at = 24;
        many = 260;
    } else if (version == 2 && told.size() >= 28) {
        at = 28;
        many = static_cast<std::size_t>(little(told, 24, 4));
    } else {
        return std::nullopt;
    }

    if (told.size() < at + many * 2) return std::nullopt;

    std::wstring from;

    for (std::size_t one = 0; one < many; ++one) {
        const auto letter = static_cast<wchar_t>(little(told, at + one * 2, 2));

        if (letter == L'\0') break;

        from += letter;
    }

    if (from.empty()) return std::nullopt;

    // FILETIME counts tenths of a microsecond from 1601; the Unix epoch is that many of them later.
    constexpr std::int64_t unix_epoch = 116444736000000000LL;
    const auto stamp = static_cast<std::int64_t>(little(told, 16, 8));
    std::wstring named = record.filename().native();

    named[1] = L'R';

    return Thrown{record.parent_path() / named, path{from}, Instant{std::chrono::nanoseconds{(stamp - unix_epoch) * 100}}, little(told, 8, 8)};
}

}

// The user's own bins: $Recycle.Bin\<SID> of each fixed or removable drive that has one.
std::vector<path> trashes_at() {
    TAL_OFF_LOOP("trashes_at");

    const std::wstring sid = own_sid();
    std::vector<path> made;

    if (sid.empty()) return made;

    for (const path& root : local_roots_at()) {
        const path bin = root / L"$Recycle.Bin" / sid;

        if (kind_at(bin) == Kind::folder) made.push_back(bin);
    }

    return made;
}

// Where the records of the user's bins lie: in the bins themselves, beside their entries.
std::vector<path> trash_records_at() {
    TAL_OFF_LOOP("trash_records_at");

    return trashes_at();
}

// What the user's bins hold, from their records ($I…). A record that cannot be read, or whose
// entry is gone, is passed.
std::vector<Thrown> thrown_at() {
    TAL_OFF_LOOP("thrown_at");

    std::vector<Thrown> made;

    for (const path& bin : trashes_at()) {
        for (const Entry& one : list_whole_at(bin)) {
            const std::wstring named = one.where.filename().native();

            if (one.kind != Kind::file || named.size() < 3 || named.rfind(L"$I", 0) != 0) continue;

            try {
                std::optional<Thrown> found = recorded(one.where);

                if (found && kind_at(found->kept) != Kind::none) made.push_back(std::move(*found));
            } catch (const ::tal::Trouble&) {
                continue;
            }
        }
    }

    return made;
}

#else

namespace {

// The path written as the Trash specification wants it in a `.trashinfo`: every byte that is not
// unreserved in a URI as %XX, the slashes kept.
[[nodiscard]] std::string escaped(const std::string& plain) {
    static constexpr char digits[] = "0123456789ABCDEF";

    std::string made;

    for (const char one : plain) {
        const auto byte = static_cast<unsigned char>(one);
        const bool kept = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') ||
                          byte == '-' || byte == '_' || byte == '.' || byte == '~' || byte == '/';

        if (kept) {
            made += one;
        } else {
            made += '%';
            made += digits[byte >> 4U];
            made += digits[byte & 0x0FU];
        }
    }

    return made;
}

// The device a path lies on, or none when it cannot be asked.
[[nodiscard]] std::optional<dev_t> device_of(const path& where) {
    struct stat told {};

    if (::lstat(where.c_str(), &told) != 0) return std::nullopt;

    return told.st_dev;
}

// The top of the medium that holds the path: the highest folder above it on the same device.
[[nodiscard]] path top_of(const path& where) {
    const std::optional<dev_t> device = device_of(where);
    path top = where.parent_path();

    while (top.has_parent_path() && top != top.parent_path()) {
        if (device_of(top.parent_path()) != device) break;

        top = top.parent_path();
    }

    return top;
}

// The home trash: $XDG_DATA_HOME/Trash, or ~/.local/share/Trash.
[[nodiscard]] path home_trash() {
    if (const char* data = std::getenv("XDG_DATA_HOME"); data != nullptr && *data == '/') return path{data} / "Trash";

    if (const char* home = std::getenv("HOME"); home != nullptr && *home == '/') return path{home} / ".local/share/Trash";

    return {};
}

// A folder the trash needs, made for its owner alone when it is missing.
void make_private(const path& where) {
    std::error_code trouble;

    stood::create_directories(where, trouble);

    if (trouble) throw ::tal::Trouble{trouble, "Cannot make the trash.", core::told(where).text()};

    (void)::chmod(where.c_str(), 0700);
}

// The trash for what lies at `where`, and the folder its paths in `.trashinfo` are relative to
// (empty for the home trash, whose paths are absolute); the home trash whatever its medium when
// `at_home`.
[[nodiscard]] std::pair<path, path> trash_for(const path& where, bool at_home) {
    const path home = home_trash();

    if (at_home && home.empty()) throw ::tal::Trouble{::tal::Kind::unsupported, "There is no trash here.", core::told(where).text()};

    if (!home.empty()) {
        make_private(home);

        if (at_home || device_of(home) == device_of(where)) return {home, {}};
    }

    const path top = top_of(where);
    const std::string user = std::to_string(::getuid());
    const path shared = top / ".Trash";
    struct stat told {};

    // A `.Trash` the administrator made counts only when it is a real folder with the sticky bit:
    // anything else could be a trap laid by another user.
    if (::lstat(shared.c_str(), &told) == 0 && S_ISDIR(told.st_mode) && (told.st_mode & S_ISVTX) != 0) {
        make_private(shared / user);

        return {shared / user, top};
    }

    make_private(top / (".Trash-" + user));

    return {top / (".Trash-" + user), top};
}

// The local time now as the specification writes it: 2026-11-08T16:04:00.
[[nodiscard]] std::string stamped_now() {
    const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm fields{};

    (void)localtime_r(&now, &fields);

    char made[32] = {};

    (void)std::strftime(made, sizeof made, "%Y-%m-%dT%H:%M:%S", &fields);

    return made;
}

}

// Makes room in the trash for the entry at `where`: its `.trashinfo`, made exclusively under a free
// name, and gives the place in `files` it is to be moved to. The trash is that of its medium, or
// the home trash when `at_home`. A room not used is given up with `forget_trashed_at`.
path reserved_in_trash_at(const path& where, bool at_home) {
    TAL_OFF_LOOP("reserved_in_trash_at");

    const auto [trash, relative] = trash_for(where, at_home);

    make_private(trash / "files");
    make_private(trash / "info");

    const std::string own = where.filename().native();
    const std::string stem = where.stem().native();
    const std::string extension = where.extension().native();
    const std::string shown = relative.empty() ? where.native() : where.lexically_relative(relative).native();
    const std::string said = "[Trash Info]\nPath=" + escaped(shown) + "\nDeletionDate=" + stamped_now() + "\n";

    for (int number = 1; number <= 1000; ++number) {
        const std::string name = number == 1 ? own : stem + "." + std::to_string(number) + extension;
        const path info = trash / "info" / (name + ".trashinfo");
        const int made = ::open(info.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);

        if (made < 0) {
            if (errno == EEXIST) continue;

            throw ::tal::Trouble{core::last_error(), "Cannot write into the trash.", core::told(info).text()};
        }

        const ssize_t put = ::write(made, said.data(), said.size());
        const std::error_code put_why = last_error();

        ::close(made);

        if (put != static_cast<ssize_t>(said.size())) {
            ::unlink(info.c_str());

            throw ::tal::Trouble{put_why, "Cannot write into the trash.", core::told(info).text()};
        }

        const path into = trash / "files" / name;
        struct stat taken {};

        // A name taken in `files` without its `.trashinfo` (another program's leftover) is passed.
        if (::lstat(into.c_str(), &taken) == 0) {
            ::unlink(info.c_str());

            continue;
        }

        return into;
    }

    throw ::tal::Trouble{::tal::Kind::full, "The trash has no free name for it.", core::told(where).text()};
}

// Throws the entry into the trash of its medium: room is made for it (`reserved_in_trash_at`), then
// it is renamed into the place given. A rename that fails takes the `.trashinfo` back, so the trash
// never tells of something it does not hold.
path trashed_at(const path& where) {
    TAL_OFF_LOOP("trashed_at");

    const path into = reserved_in_trash_at(where, false);

    if (::rename(where.c_str(), into.c_str()) == 0) return into;

    const std::error_code why = last_error();

    forget_trashed_at(into);

    throw ::tal::Trouble{why, "Cannot move it to the trash.", core::told(where).text()};
}

// Forgets an entry given back from the trash or removed from it, `kept` being where `files` held
// it: its `.trashinfo` goes. One already gone is no trouble.
void forget_trashed_at(const path& kept) {
    TAL_OFF_LOOP("forget_trashed_at");

    const path info = kept.parent_path().parent_path() / "info" / (kept.filename().native() + ".trashinfo");

    (void)::unlink(info.c_str());
}

namespace {

// Whether a real folder (not a link to one) is at the path.
[[nodiscard]] bool real_folder(const path& where) {
    struct stat told {};

    return ::lstat(where.c_str(), &told) == 0 && S_ISDIR(told.st_mode);
}

// The text of a path as a `.trashinfo` writes it: every %XX the byte it stands for.
[[nodiscard]] std::string unescaped(const std::string& written) {
    std::string made;

    for (std::size_t at = 0; at < written.size(); ++at) {
        if (written[at] == '%' && at + 2 < written.size()) {
            const std::string digits = written.substr(at + 1, 2);
            char* end = nullptr;
            const long byte = std::strtol(digits.c_str(), &end, 16);

            if (end == digits.c_str() + 2) {
                made += static_cast<char>(byte);
                at += 2;

                continue;
            }
        }

        made += written[at];
    }

    return made;
}

// The folder the paths of the trash's `.trashinfo` are relative to: none for the home trash, the
// top of the medium for `.Trash/$uid` and `.Trash-$uid`.
[[nodiscard]] path relative_of(const path& trash) {
    if (trash == home_trash()) return {};

    const std::string named = trash.filename().native();

    return named.rfind(".Trash-", 0) == 0 ? trash.parent_path() : trash.parent_path().parent_path();
}

// The sizes of the folders of the trash, from its `directorysizes`: by the name in `files`, each
// only while its `.trashinfo` is as old as the line says (an older line tells of another folder of
// the same name).
[[nodiscard]] std::map<std::string, std::uintmax_t> folder_sizes(const path& trash) {
    std::map<std::string, std::uintmax_t> made;
    std::string text;

    try {
        const Bytes told = read_whole(trash / "directorysizes");

        text.assign(reinterpret_cast<const char*>(told.data()), told.size());
    } catch (const ::tal::Trouble&) {
        return made;
    }

    std::size_t from = 0;

    while (from < text.size()) {
        std::size_t to = text.find('\n', from);

        if (to == std::string::npos) to = text.size();

        const std::string line = text.substr(from, to - from);
        unsigned long long size = 0;
        long long stamp = 0;
        int read = 0;

        from = to + 1;

        if (std::sscanf(line.c_str(), "%llu %lld %n", &size, &stamp, &read) < 2 || read <= 0) continue;

        const std::string named = unescaped(line.substr(static_cast<std::size_t>(read)));
        const path info = trash / "info" / (named + ".trashinfo");
        struct stat told {};

        if (::stat(info.c_str(), &told) == 0 && static_cast<long long>(told.st_mtime) == stamp) made[named] = size;
    }

    return made;
}

// The entry of the trash its `.trashinfo` at `info` tells of: where it was and when it was thrown
// away, the entry itself in `files` under the same name. None for a `.trashinfo` without its
// entry, or without a path.
[[nodiscard]] std::optional<Thrown> recorded(const path& trash, const path& info, const std::map<std::string, std::uintmax_t>& sizes) {
    std::string named = info.filename().native();

    named.resize(named.size() - std::string{".trashinfo"}.size());

    const path kept = trash / "files" / named;
    struct stat there {};

    if (::lstat(kept.c_str(), &there) != 0) return std::nullopt;

    const Bytes told = read_whole(info);
    const std::string text(reinterpret_cast<const char*>(told.data()), told.size());
    std::optional<std::string> written;
    std::optional<Instant> when;
    bool grouped = false;
    std::size_t from = 0;

    while (from < text.size()) {
        std::size_t to = text.find('\n', from);

        if (to == std::string::npos) to = text.size();

        std::string line = text.substr(from, to - from);

        from = to + 1;

        if (!line.empty() && line.back() == '\r') line.pop_back();

        if (!line.empty() && line.front() == '[') {
            grouped = line == "[Trash Info]";

            continue;
        }

        if (!grouped) continue;

        if (line.rfind("Path=", 0) == 0) written = unescaped(line.substr(5));

        if (line.rfind("DeletionDate=", 0) == 0) {
            std::tm fields{};

            // The local time of the throwing, without a zone, as the specification writes it.
            if (std::sscanf(line.c_str() + 13, "%d-%d-%dT%d:%d:%d", &fields.tm_year, &fields.tm_mon, &fields.tm_mday, &fields.tm_hour, &fields.tm_min,
                            &fields.tm_sec) == 6) {
                fields.tm_year -= 1900;
                fields.tm_mon -= 1;
                fields.tm_isdst = -1;

                const std::time_t stamp = std::mktime(&fields);

                if (stamp != -1) when = std::chrono::time_point_cast<std::chrono::nanoseconds>(std::chrono::system_clock::from_time_t(stamp));
            }
        }
    }

    if (!written || written->empty()) return std::nullopt;

    const path relative = relative_of(trash);
    const path whence = written->front() == '/' || relative.empty() ? path{*written} : relative / *written;
    const auto sized = sizes.find(named);

    return Thrown{kept, whence, when.value_or(Instant{}), sized == sizes.end() ? std::nullopt : std::optional<std::uintmax_t>{sized->second}};
}

}

// The user's trashes that are there: the home trash and, on each local medium, `.Trash/$uid` (in a
// `.Trash` the administrator made, sticky and real) and `.Trash-$uid`.
std::vector<path> trashes_at() {
    TAL_OFF_LOOP("trashes_at");

    std::vector<path> made;
    const auto add = [&made](const path& one) {
        if (real_folder(one) && std::find(made.begin(), made.end(), one) == made.end()) made.push_back(one);
    };

    if (const path home = home_trash(); !home.empty()) add(home);

    const std::string user = std::to_string(::getuid());

    for (const path& top : local_roots_at()) {
        const path shared = top / ".Trash";
        struct stat told {};

        if (::lstat(shared.c_str(), &told) == 0 && S_ISDIR(told.st_mode) && (told.st_mode & S_ISVTX) != 0) add(shared / user);

        add(top / (".Trash-" + user));
    }

    return made;
}

// Where the records of the user's trashes lie: their folders `info` that are there.
std::vector<path> trash_records_at() {
    TAL_OFF_LOOP("trash_records_at");

    std::vector<path> made;

    for (const path& trash : trashes_at())
        if (real_folder(trash / "info")) made.push_back(trash / "info");

    return made;
}

// What the user's trashes hold, from their `.trashinfo`. One that cannot be read, or whose entry is
// gone, is passed.
std::vector<Thrown> thrown_at() {
    TAL_OFF_LOOP("thrown_at");

    std::vector<Thrown> made;

    for (const path& trash : trashes_at()) {
        if (!real_folder(trash / "info")) continue;

        const std::map<std::string, std::uintmax_t> sizes = folder_sizes(trash);

        for (const Entry& one : list_whole_at(trash / "info")) {
            const std::string named = one.where.filename().native();

            if (one.kind != Kind::file || named.size() <= 10 || named.compare(named.size() - 10, 10, ".trashinfo") != 0) continue;

            try {
                std::optional<Thrown> found = recorded(trash, one.where, sizes);

                if (found) made.push_back(std::move(*found));
            } catch (const ::tal::Trouble&) {
                continue;
            }
        }
    }

    return made;
}

#endif

}
