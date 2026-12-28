#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <utility>

#include "tal/controls.hpp"
#include "tal/json.hpp"
#include "tal/trouble.hpp"
#include "tal/workspace.hpp"

// tal-saving-fuzz: any bytes as the text of a saved layout of panes. Reading it either gives cards
// and panes or throws `Trouble`; held by a workspace and saved, they read back into ones that save
// the same. Anything else (another exception, a different record the second time, a crash) is a
// finding.

namespace {

// The words of the panes, none of which matters here.
class Silent : public tal::workspace::Words {
public:
    [[nodiscard]] std::string open_card() const override { return {}; }

    [[nodiscard]] std::string move_here() const override { return {}; }

    [[nodiscard]] std::string already_here() const override { return {}; }

    [[nodiscard]] std::string to_pane(std::size_t) const override { return {}; }

    [[nodiscard]] std::string make_pane() const override { return {}; }

    [[nodiscard]] std::string to_new_pane(tal::workspace::Side) const override { return {}; }

    [[nodiscard]] std::string to_layouts() const override { return {}; }

    [[nodiscard]] std::string to_cell(std::size_t, std::size_t) const override { return {}; }

    [[nodiscard]] std::string closing() const override { return {}; }

    [[nodiscard]] std::string close_card() const override { return {}; }

    [[nodiscard]] std::string layout() const override { return {}; }

    [[nodiscard]] std::string layouts() const override { return {}; }

    [[nodiscard]] std::string new_pane() const override { return {}; }

    [[nodiscard]] std::string placing(const std::string&) const override { return {}; }

    [[nodiscard]] std::string placing_hint() const override { return {}; }
};

// A card of nothing, with a view of nothing.
class Blank : public tal::workspace::Card {
public:
    explicit Blank(const tal::json::Value& record) { take_id(record); }

    [[nodiscard]] std::string kind() const override { return "blank"; }

    [[nodiscard]] std::string title() const override { return id(); }

    [[nodiscard]] bool programmed() const override { return false; }

    [[nodiscard]] tal::json::Value saved() const override { return recorded(); }

    [[nodiscard]] std::shared_ptr<tal::workspace::View> viewed() override;
};

// The view of a blank card.
class BlankView : public tal::workspace::View {
public:
    using View::View;

    void focus_in() override {}
};

std::shared_ptr<tal::workspace::View> Blank::viewed() { return std::make_shared<BlankView>(shared_from_this()); }

// Blank cards out of objects.
struct Blanks : tal::workspace::CardSource {
    [[nodiscard]] std::shared_ptr<tal::workspace::Card> restored(const tal::json::Value& record) override {
        if (record.kind() != tal::json::Kind::object) throw tal::Trouble{tal::Kind::malformed, "Not a card."};

        return std::make_shared<Blank>(record);
    }
};

// What a workspace saves once it holds the layout `record`.
std::string saved_again(const tal::json::Value& record) {
    Blanks source;
    tal::workspace::Workspace space{std::make_shared<Silent>()};
    tal::workspace::Arrangement made = tal::workspace::arranged(record, source);

    space.hold(std::move(made.decks), made.shape);

    return tal::json::written(space.saved());
}

}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::string text(reinterpret_cast<const char*>(data), size);
    std::string first;

    try {
        first = saved_again(tal::json::parsed(text));
    } catch (const tal::Trouble&) {
        return 0;
    }

    if (saved_again(tal::json::parsed(first)) != first) std::abort();

    return 0;
}
