#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "tal/bytes.hpp"
#include "tal/fs.hpp"
#include "tal/path.hpp"
#include "tal/port.hpp"
#include "tal/progress.hpp"
#include "tal/task.hpp"

namespace tal::archive {

enum class Format { zip, tar, tar_gzip, tar_xz, tar_bzip2, tar_zstd, sevenzip, rar };

enum class Refusal { none, unsafe, encrypted, method, link };

enum class Encryption { none, aes256, zipcrypto };

struct Lock {
    std::string password;
    Encryption encryption = Encryption::aes256;
    bool names = false;
};

struct Member {
    Path name;
    fs::Type type = fs::Type::file;
    std::uint64_t size = 0;
    std::uint64_t packed = 0;
    std::chrono::system_clock::time_point modified;
    std::optional<std::uint16_t> rights;
    Refusal refusal = Refusal::none;
    std::string stored;
    std::string method;
};

struct Pick {
    Path inner;
    Path to;
};

struct Piece {
    Path from;
    Path inner;
};

struct Change {
    enum class Kind { add, remove, rename, make };

    Kind kind = Kind::add;
    Path inner;
    Path from;
    Path to;
};

struct Listed {
    Listed() = default;
    virtual ~Listed();

    Listed(const Listed&) = delete;
    Listed& operator=(const Listed&) = delete;

    Format format = Format::zip;
    std::vector<Member> members;
    Encryption encryption = Encryption::none;
    bool names_hidden = false;
};

class Unpacking {
public:
    Unpacking() = default;
    virtual ~Unpacking() = default;

    Unpacking(const Unpacking&) = delete;
    Unpacking& operator=(const Unpacking&) = delete;

    [[nodiscard]] virtual Task<std::optional<std::size_t>> next() = 0;

    [[nodiscard]] virtual Task<std::optional<Bytes>> more() = 0;
};

class Packing {
public:
    Packing() = default;
    virtual ~Packing() = default;

    Packing(const Packing&) = delete;
    Packing& operator=(const Packing&) = delete;

    [[nodiscard]] virtual Task<std::optional<Member>> next() = 0;

    [[nodiscard]] virtual Task<std::optional<Bytes>> more() = 0;
};

class Archiving : public Adapter {
public:
    static constexpr std::string_view kind = "archiving";

    [[nodiscard]] static std::shared_ptr<Archiving> builtin();

    [[nodiscard]] virtual bool reads(Format format) const = 0;

    [[nodiscard]] virtual bool writes(Format format) const;

    [[nodiscard]] virtual bool decrypts(Format format) const;

    [[nodiscard]] virtual std::vector<Encryption> encrypts(Format format) const;

    [[nodiscard]] virtual bool hides_names(Format format) const;

    [[nodiscard]] virtual Task<std::shared_ptr<const Listed>> listed(fs::File file, Path where, Format format, std::optional<std::string> password) = 0;

    [[nodiscard]] virtual Task<std::unique_ptr<Unpacking>> unpacked(std::shared_ptr<const Listed> listed, fs::File file, std::vector<std::size_t> wanted) = 0;

    [[nodiscard]] virtual Task<void> packed(fs::File into, Format format, Packing& from, std::optional<Lock> lock);
};

class Chain final : public Archiving {
public:
    explicit Chain(std::vector<std::shared_ptr<Archiving>> links, std::string name = "chain");

    [[nodiscard]] std::string_view name() const override { return name_; }

    [[nodiscard]] bool reads(Format format) const override;

    [[nodiscard]] bool writes(Format format) const override;

    [[nodiscard]] bool decrypts(Format format) const override;

    [[nodiscard]] std::vector<Encryption> encrypts(Format format) const override;

    [[nodiscard]] bool hides_names(Format format) const override;

    [[nodiscard]] Task<std::shared_ptr<const Listed>> listed(fs::File file, Path where, Format format, std::optional<std::string> password) override;

    [[nodiscard]] Task<std::unique_ptr<Unpacking>> unpacked(std::shared_ptr<const Listed> listed, fs::File file, std::vector<std::size_t> wanted) override;

    [[nodiscard]] Task<void> packed(fs::File into, Format format, Packing& from, std::optional<Lock> lock) override;

private:
    [[nodiscard]] Archiving* reading(Format format) const;

    [[nodiscard]] Archiving* writing(Format format) const;

    [[nodiscard]] Archiving* encrypting(Format format) const;

    std::vector<std::shared_ptr<Archiving>> links_;
    std::string name_;
};

class Archive {
public:
    struct Held;

    Archive() = default;

    explicit Archive(std::shared_ptr<Held> held);

    [[nodiscard]] bool held() const { return held_ != nullptr; }

    [[nodiscard]] const Path& where() const;

    [[nodiscard]] Format format() const;

    [[nodiscard]] const std::vector<Member>& members() const;

    [[nodiscard]] std::optional<std::size_t> found(const Path& inner) const;

    [[nodiscard]] std::vector<std::size_t> within(const Path& folder) const;

    [[nodiscard]] Task<std::vector<Member>> extracted(std::vector<Pick> picks, fs::Conflict how = fs::Conflict::fail, Progress* progress = nullptr) const;

    [[nodiscard]] Task<std::unique_ptr<Unpacking>> unpacked(std::vector<std::size_t> members) const;

    [[nodiscard]] Task<Bytes> read(std::size_t member, fs::Range part = {}) const;

    [[nodiscard]] bool writable() const;

    [[nodiscard]] Task<std::vector<Member>> rewritten(std::vector<Change> changes, Path into, Port<fs::Files> sources = Port<fs::Files>{}, Progress* progress = nullptr) const;

private:
    std::shared_ptr<Held> held_;
};

[[nodiscard]] std::optional<Format> format_of(const Path& name);

[[nodiscard]] Task<Archive> opened(Path where, Port<fs::Files> files = Port<fs::Files>{}, Port<Archiving> archiving = Port<Archiving>{}, std::optional<std::string> password = std::nullopt);

[[nodiscard]] Task<std::vector<Member>> packed(Path into, Format format, std::vector<Piece> pieces, Port<fs::Files> files = Port<fs::Files>{}, Port<Archiving> archiving = Port<Archiving>{},
                                               Progress* progress = nullptr, std::optional<Lock> lock = std::nullopt);

class Gunzip {
public:
    Gunzip();

    ~Gunzip();

    Gunzip(Gunzip&& other) noexcept;
    Gunzip& operator=(Gunzip&& other) noexcept;
    Gunzip(const Gunzip&) = delete;
    Gunzip& operator=(const Gunzip&) = delete;

    [[nodiscard]] Bytes feed(std::span<const std::byte> given);

    [[nodiscard]] bool ended() const;

    struct Held;

private:
    std::unique_ptr<Held> held_;
};

[[nodiscard]] Bytes gzipped(std::span<const std::byte> given);

}

namespace tal::fs {

class Archives final : public Files {
public:
    class Key {
    public:
        Key() = default;

        [[nodiscard]] bool held() const { return lock_ != nullptr; }

    private:
        friend class Archives;

        struct Lock;

        std::shared_ptr<Lock> lock_;
    };

    explicit Archives(Port<Files> inner, Port<archive::Archiving> archiving = Port<archive::Archiving>{});

    [[nodiscard]] std::string_view name() const override { return "archives"; }

    [[nodiscard]] Task<std::optional<archive::Archive>> archive_of(const Path& one);

    [[nodiscard]] Task<Key> unlock(Path archive, std::string password);

    [[nodiscard]] Key key_of(const Path& archive) const;

    [[nodiscard]] std::shared_ptr<Archives> over(Port<Files> beneath) const;

    [[nodiscard]] Task<std::vector<Entry>> list(const Path& folder) override;

    [[nodiscard]] Listing listing(const Path& folder, std::size_t most = 256) override;

    [[nodiscard]] Task<std::vector<Entry>> walk(const Path& folder) override;

    [[nodiscard]] Task<std::optional<Entry>> look(const Path& one) override;

    [[nodiscard]] Task<std::optional<Bytes>> read(const Path& file, Range part = {}) override;

    [[nodiscard]] Task<void> write(const Path& file, Bytes what, Writing how = {}) override;

    [[nodiscard]] Task<File> open(const Path& file, Mode how = Mode::read) override;

    [[nodiscard]] Task<void> make(const Path& folder) override;

    [[nodiscard]] Task<void> move(const Path& from, const Path& to, Moving how = {}) override;

    [[nodiscard]] Task<void> copy(const Path& from, const Path& to, Copying how = {}) override;

    [[nodiscard]] Task<void> remove(const Path& what, Removing how = {}) override;

    [[nodiscard]] Task<Trashed> trash(const Path& what) override;

    [[nodiscard]] Task<void> restore(const Trashed& one, Conflict how = Conflict::fail) override;

    [[nodiscard]] Task<std::vector<Binned>> binned() override;

    [[nodiscard]] Task<void> erase(const Trashed& one) override;

    [[nodiscard]] Task<Watch> watch_trash() override;

    [[nodiscard]] Task<void> change(const Path& what, Changing how) override;

    [[nodiscard]] Task<void> link(const Path& where, const Path& onto) override;

    [[nodiscard]] Task<Path> canonical(const Path& one) override;

    [[nodiscard]] Task<Volume> volume(const Path& one) override;

    [[nodiscard]] Task<std::vector<Volume>> volumes() override;

    [[nodiscard]] Task<std::optional<Path>> known(Known which) override;

    [[nodiscard]] Task<Watch> watch(const Path& folder, bool deep = false) override;

    [[nodiscard]] Task<std::vector<Connection>> connections() override;

    [[nodiscard]] Task<Path> reach(Share one) override;

    [[nodiscard]] Task<Path> connect(Share one, bool again = false) override;

    [[nodiscard]] Task<Path> connect(Share one, std::string user, std::string password, bool remember) override;

    [[nodiscard]] Task<std::vector<std::string>> shares(Share server) override;

private:
    struct State;

    std::shared_ptr<State> state_;
};

}
