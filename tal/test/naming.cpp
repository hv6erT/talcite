#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tal/testing.hpp"

// Comments are the documentation of this code, so a name quoted in one with backticks has to
// exist. A comment that speaks of things that are gone looks true and is therefore worse than
// no comment at all.
//
// A name is checked against the document that defines it:
//
//   C++ name   - the code of the library, the tests and the demos, with comments left out
//   skin role  - a string in the code, since a role is named where it is given
//   file name  - the files of the project
//
// Dotted forms that are neither a role nor a file are expressions (`kept_.clear`, `seen.size`),
// not names: the library has no keyed documents to check them against.
//
// Comments are left out of the code that names are looked up in; otherwise every quoted name
// would prove itself. For the same reason this file's own code is left out too. A name from
// elsewhere (OpenSSL, Win32, POSIX, skin keys of Midnight Commander) or an idea not taken is
// written without backticks: why something is not here belongs to the sentence that says so, not
// to a list of exceptions in the test.
//
// A qualified name (`Page::hold`) is checked harder: it has to appear in the code as written, or
// its member has to appear in the body of the class, its own or inherited.
//
// Headers carry no comments at all, public or internal: what a name in a header does not say for
// itself is said next to its definition, in the `.cpp` file.

namespace {

namespace stood = std::filesystem;

// The project root, counted from this file: `naming.cpp` lies two directories below it.
stood::path root() { return stood::path{__FILE__}.parent_path().parent_path().parent_path(); }

// The whole content of a file, or nothing when it cannot be read.
std::string slurped(const stood::path& where) {
    std::ifstream input{where, std::ios::binary};

    std::ostringstream held;

    held << input.rdbuf();

    return held.str();
}

// Whether the text ends with the given tail.
bool ends(std::string_view whole, std::string_view tail) {
    return whole.size() >= tail.size() &&
           whole.compare(whole.size() - tail.size(), tail.size(), tail) == 0;
}

// Whether the file is C++ code: a `.cpp` or `.hpp` file.
bool coded(const stood::path& one) {
    const std::string ending = one.extension().string();

    return ending == ".hpp" || ending == ".cpp";
}

// Whether the character can be part of an identifier.
bool wordy(char one) { return std::isalnum(static_cast<unsigned char>(one)) != 0 || one == '_'; }

struct Comment {
    std::size_t line = 0;
    std::string text;
};

struct Split {
    std::string code;
    std::vector<Comment> comments;
};

// A source file taken apart into code and comments. Comments become spaces in the code, so that
// line numbers stay; string and character literals, raw strings included, stay code, so that
// `https://` in a string is not a comment. An apostrophe right after a letter or digit is a digit
// separator (`1'000`), not the start of a character literal.
Split split(std::string_view source) {
    Split made;

    made.code.reserve(source.size());

    std::size_t line = 1;
    std::size_t at = 0;

    const auto keep = [&](char one) {
        if (one == '\n') ++line;

        made.code += one;
    };

    while (at < source.size()) {
        const char one = source[at];

        if (source.compare(at, 2, "//") == 0) {
            const std::size_t end = std::min(source.find('\n', at), source.size());

            made.comments.push_back({line, std::string{source.substr(at + 2, end - at - 2)}});
            made.code.append(end - at, ' ');
            at = end;

            continue;
        }

        if (source.compare(at, 2, "/*") == 0) {
            const std::size_t end = std::min(source.find("*/", at + 2), source.size());
            const std::size_t stop = std::min(end + 2, source.size());

            std::size_t from = at + 2;

            for (std::size_t here = from; here <= end && here < source.size(); ++here) {
                if (here == end || source[here] == '\n') {
                    made.comments.push_back({line, std::string{source.substr(from, here - from)}});

                    if (here < end) {
                        ++line;
                        from = here + 1;
                    }
                }
            }

            for (std::size_t here = at; here < stop; ++here) made.code += source[here] == '\n' ? '\n' : ' ';

            at = stop;

            continue;
        }

        const bool after_word = at > 0 && wordy(source[at - 1]);

        if (one == '"' && at > 0 && source[at - 1] == 'R' &&
            (at < 2 || !wordy(source[at - 2]) || std::string_view{"8LuU"}.find(source[at - 2]) != std::string_view::npos)) {
            const std::size_t open = source.find('(', at);

            if (open != std::string_view::npos) {
                const std::string closer = ")" + std::string{source.substr(at + 1, open - at - 1)} + "\"";
                const std::size_t end = std::min(source.find(closer, open), source.size());
                const std::size_t stop = std::min(end + closer.size(), source.size());

                for (std::size_t here = at; here < stop; ++here) keep(source[here]);

                at = stop;

                continue;
            }
        }

        if (one == '"' || (one == '\'' && !after_word)) {
            keep(one);
            ++at;

            while (at < source.size() && source[at] != one && source[at] != '\n') {
                if (source[at] == '\\' && at + 1 < source.size()) keep(source[at++]);

                keep(source[at++]);
            }

            if (at < source.size()) keep(source[at++]);

            continue;
        }

        keep(one);
        ++at;
    }

    return made;
}

// The code of the sources, without comments. This file's own code stays out (see the note at
// the top).
std::string gathered(const stood::path& from) {
    std::string whole;

    if (!stood::exists(from)) return whole;

    for (const auto& one : stood::recursive_directory_iterator{from})
        if (one.is_regular_file() && coded(one.path()) && one.path().filename() != "naming.cpp")
            whole += split(slurped(one.path())).code + '\n';

    return whole;
}

// A whole word, not a piece of another: `put` must not count because of `output`.
bool present(std::string_view whole, std::string_view stem) {
    if (stem.empty()) return false;

    for (std::size_t at = whole.find(stem); at != std::string_view::npos;
         at = whole.find(stem, at + 1)) {
        const bool before = at == 0 || !wordy(whole[at - 1]);
        const bool after = at + stem.size() == whole.size() || !wordy(whole[at + stem.size()]);

        if (before && after) return true;
    }

    return false;
}

// The body of a class or struct of the given name and the list of its bases. The word `class` or
// `struct` is looked for before the name, so that a use is not taken for a declaration, and
// forward declarations (`class Node;`) are skipped, as they have no body. An attribute between
// the word and the name (`class [[nodiscard]] Promise`) is stepped over.
struct Told {
    std::string body;
    std::vector<std::string> above;
};

// Every class or struct of the given name found in the code, with its body and bases.
std::vector<Told> told(std::string_view whole, std::string_view name) {
    std::vector<Told> every;

    for (std::size_t at = whole.find(name); at != std::string_view::npos;
         at = whole.find(name, at + 1)) {
        if (at + name.size() < whole.size() && wordy(whole[at + name.size()])) continue;

        std::size_t back = at;

        while (back > 0 && (whole[back - 1] == ' ' || whole[back - 1] == '\t')) --back;

        if (back >= 2 && whole.substr(back - 2, 2) == "]]") {
            const std::size_t open = whole.rfind("[[", back - 2);

            if (open != std::string_view::npos) {
                back = open;

                while (back > 0 && (whole[back - 1] == ' ' || whole[back - 1] == '\t')) --back;
            }
        }

        const bool klass = back >= 5 && whole.substr(back - 5, 5) == "class";
        const bool structure = back >= 6 && whole.substr(back - 6, 6) == "struct";

        if (!klass && !structure) continue;

        Told made;

        std::size_t here = at + name.size();
        std::string bases;

        while (here < whole.size() && whole[here] != '{' && whole[here] != ';') {
            bases += whole[here];
            ++here;
        }

        if (here == whole.size() || whole[here] == ';') continue;

        std::size_t deep = 0;
        const std::size_t from = here;

        for (; here < whole.size(); ++here) {
            if (whole[here] == '{') ++deep;
            else if (whole[here] == '}' && --deep == 0) break;
        }

        made.body = std::string{whole.substr(from, here - from)};

        std::string word;

        for (const char one : bases) {
            if (wordy(one)) {
                word += one;
            } else {
                if (word.size() > 2 && word != "public" && word != "private" &&
                    word != "protected" && word != "virtual")
                    made.above.push_back(word);

                word.clear();
            }
        }

        if (!word.empty() && word != "public" && word != "private" && word != "protected")
            made.above.push_back(word);

        every.push_back(std::move(made));
    }

    return every;
}

struct Named {
    std::set<std::string> files;
    std::string code;
    std::string build;
};

constexpr const char* bases[] = {"tal"};

// Everything names are checked against, gathered once per test.
Named taken() {
    Named made;

    const stood::path here = root();

    for (const char* base : bases) made.code += gathered(here / base);

    for (const char* one : {"CMakeLists.txt", "CMakePresets.json", "tal/CMakeLists.txt"})
        made.build += slurped(here / one) + '\n';

    for (const auto& one : stood::directory_iterator{here})
        if (one.is_regular_file()) made.files.insert(one.path().filename().string());

    for (const char* base : bases)
        for (const auto& one : stood::recursive_directory_iterator{here / base})
            if (one.is_regular_file()) made.files.insert(one.path().filename().string());

    return made;
}

// A qualified name either appears in the code as written, or its member lies in the body of the
// class, its own or inherited: `Page::caret` comes from `Node`.
bool inherited(const Named& all, const std::string& owner, const std::string& stem, int deep) {
    if (deep > 4) return false;

    for (const Told& one : told(all.code, owner)) {
        if (present(one.body, stem)) return true;

        for (const std::string& up : one.above)
            if (inherited(all, up, stem, deep + 1)) return true;
    }

    return false;
}

// Whether the text is a single C++ identifier.
bool identifier(std::string_view one) {
    if (one.empty() || (!std::isalpha(static_cast<unsigned char>(one[0])) && one[0] != '_'))
        return false;

    return std::all_of(one.begin(), one.end(), wordy);
}

// `Node` or `Page::hold`; `name()` counts the same as `name`.
bool cplusplus(std::string_view one, std::string& owner, std::string& stem) {
    const std::size_t colon = one.find("::");

    if (colon == std::string_view::npos) {
        if (!identifier(one)) return false;

        owner.clear();
        stem = std::string{one};

        return true;
    }

    if (one.find("::", colon + 2) != std::string_view::npos) return false;

    if (!identifier(one.substr(0, colon)) || !identifier(one.substr(colon + 2))) return false;

    owner = std::string{one.substr(0, colon)};
    stem = std::string{one.substr(colon + 2)};

    return true;
}

// `one.two`, `node.cpp`: parts separated by dots, without the characters that would make a
// pattern (`tal.panel.name.*`) or a piece of code out of it.
bool dotted(std::string_view one) {
    if (one.empty() || one.find('.') == std::string_view::npos) return false;

    bool fresh = true;

    for (const char letter : one) {
        if (letter == '.') {
            if (fresh) return false;

            fresh = true;

            continue;
        }

        if (!wordy(letter)) return false;

        fresh = false;
    }

    return !fresh;
}

// Whether the dotted text names a file, judged by its extension.
bool filed(std::string_view one) {
    for (const char* tail : {".cpp", ".hpp", ".json", ".md", ".txt", ".ini", ".c", ".h"})
        if (ends(one, tail)) return true;

    return false;
}

// Every code file of the project, by its path relative to the root, with `/` as the separator.
std::vector<std::pair<std::string, stood::path>> sources() {
    std::vector<std::pair<std::string, stood::path>> made;

    for (const char* base : bases)
        for (const auto& one : stood::recursive_directory_iterator{root() / base})
            if (one.is_regular_file() && coded(one.path()))
                made.emplace_back(one.path().lexically_relative(root()).generic_string(), one.path());

    std::sort(made.begin(), made.end());

    return made;
}

// What is wrong with one name quoted in a comment, or nothing.
std::string checked(const Named& all, std::string one) {
    if (one.size() > 2 && one.compare(one.size() - 2, 2, "()") == 0) one.resize(one.size() - 2);

    std::string owner;
    std::string stem;

    if (dotted(one)) {
        if (filed(one)) return all.files.contains(one) ? "" : "no such file";

        if (one.rfind("tal.", 0) == 0)
            return present(all.code, '"' + one + '"') ? "" : "no such role in the code";

        return "";
    }

    if (!cplusplus(one, owner, stem)) return "";

    if (!owner.empty()) {
        if (present(all.code, one) || inherited(all, owner, stem, 0)) return "";

        return "not in the code, nor in the body of " + owner;
    }

    if (stem.size() < 3) return "";

    if (present(all.code, stem) || present(all.build, stem)) return "";

    return "not in the code of the library";
}

}

TRIAL("Names: every name quoted in a comment exists") {
    const Named all = taken();
    std::vector<std::string> bad;

    for (const auto& [name, where] : sources()) {
        if (where.extension() != ".cpp") continue;

        for (const Comment& comment : split(slurped(where)).comments) {
            const std::string& text = comment.text;

            for (std::size_t at = text.find('`'); at != std::string::npos; at = text.find('`', at + 1)) {
                const std::size_t upto = text.find('`', at + 1);

                if (upto == std::string::npos) break;

                const std::string one = text.substr(at + 1, upto - at - 1);
                const std::string wrong = checked(all, one);

                if (!wrong.empty())
                    bad.push_back("  " + name + ":" + std::to_string(comment.line) + ": " + one + " - " + wrong);

                at = upto;
            }
        }
    }

    if (!bad.empty()) {
        std::string said = "names quoted in comments that do not exist:";

        for (const std::string& one : bad) said += '\n' + one;

        said += "\n\n  A name from elsewhere, or one that is gone, is written without backticks.";

        throw ::tal::testing::Failed{__FILE__, __LINE__, said};
    }
}

TRIAL("Names: headers carry no comments") {
    std::vector<std::string> bad;

    for (const auto& [name, where] : sources()) {
        if (where.extension() != ".hpp") continue;

        for (const Comment& comment : split(slurped(where)).comments)
            bad.push_back("  " + name + ":" + std::to_string(comment.line));
    }

    if (!bad.empty()) {
        std::string said = "comments in headers - they belong next to the definition, in the .cpp file:";

        for (const std::string& one : bad) said += '\n' + one;

        throw ::tal::testing::Failed{__FILE__, __LINE__, said};
    }
}

TRIAL("Names: the split keeps strings and raw strings as code") {
    const Split made = split("int a = 1'000; // one\n"
                             "const char* b = \"https://x\"; /* two\nthree */ char c = '/';\n"
                             "const char* d = R\"j(// not a comment)j\";\n");

    SAME(made.comments.size(), std::size_t{3});

    if (made.comments.size() == 3) {
        SAME(made.comments[0].line, std::size_t{1});
        SAME(made.comments[0].text, std::string{" one"});
        SAME(made.comments[1].line, std::size_t{2});
        SAME(made.comments[1].text, std::string{" two"});
        SAME(made.comments[2].line, std::size_t{3});
        SAME(made.comments[2].text, std::string{"three "});
    }

    OUGHT(made.code.find("https://x") != std::string::npos);
    OUGHT(made.code.find("// not a comment") != std::string::npos);
    OUGHT(made.code.find("one") == std::string::npos);
    SAME(std::count(made.code.begin(), made.code.end(), '\n'), std::ptrdiff_t{4});
}

namespace {

// What a preprocessor condition is on Windows: true, false, or not known (nothing). Only the names
// the code of the disk asks about are known: `_WIN32` is defined there, the POSIX file system
// paths (`TALCITE_LINUX_FS`, `TALCITE_BSD_FS`) and the POSIX systems are not. A condition of
// several parts joined by `&&` or `||` is worked out from its parts.
std::optional<bool> windowed(std::string_view condition) {
    const auto trimmed = [](std::string_view one) {
        while (!one.empty() && std::isspace(static_cast<unsigned char>(one.front())) != 0) one.remove_prefix(1);
        while (!one.empty() && std::isspace(static_cast<unsigned char>(one.back())) != 0) one.remove_suffix(1);

        return one;
    };

    condition = trimmed(condition);

    for (const std::string_view joint : {"||", "&&"}) {
        const std::size_t at = condition.find(joint);

        if (at == std::string_view::npos) continue;

        const std::optional<bool> left = windowed(condition.substr(0, at));
        const std::optional<bool> right = windowed(condition.substr(at + 2));

        if (joint == "&&") {
            if (left == false || right == false) return false;
            if (left == true && right == true) return true;
        } else {
            if (left == true || right == true) return true;
            if (left == false && right == false) return false;
        }

        return std::nullopt;
    }

    const bool negated = !condition.empty() && condition.front() == '!';

    if (negated) condition = trimmed(condition.substr(1));

    if (condition.rfind("defined", 0) == 0) condition = trimmed(condition.substr(7));

    while (!condition.empty() && condition.front() == '(' && condition.back() == ')')
        condition = trimmed(condition.substr(1, condition.size() - 2));

    std::optional<bool> made;

    if (condition == "_WIN32") made = true;

    for (const char* posix : {"TALCITE_LINUX_FS", "TALCITE_BSD_FS", "__linux__", "__APPLE__", "__FreeBSD__"})
        if (condition == posix) made = false;

    if (made && negated) made = !*made;

    return made;
}

// For every line of the code, whether it can be compiled on Windows, from the `#if` directives
// around it. A branch is out when its condition is false there, or when an earlier branch of the
// same `#if` is surely taken; a condition that is not known keeps the branch in.
std::vector<bool> on_windows(const std::string& code) {
    struct Branch {
        bool outer = true;
        bool taken = false;
        bool live = true;
    };

    std::vector<Branch> open;
    std::vector<bool> made{true};

    std::istringstream lines{code};
    std::string line;

    while (std::getline(lines, line)) {
        const std::size_t first = line.find_first_not_of(" \t");
        const bool live = open.empty() || open.back().live;

        if (first == std::string::npos || line[first] != '#') {
            made.push_back(live);

            continue;
        }

        std::string_view directive = std::string_view{line}.substr(first + 1);

        while (!directive.empty() && directive.front() == ' ') directive.remove_prefix(1);

        const auto opened = [&open, live](std::optional<bool> condition) {
            open.push_back(Branch{live, condition == true, live && condition != false});
        };

        if (directive.rfind("ifdef", 0) == 0) opened(windowed("defined(" + std::string{directive.substr(5)} + ")"));
        else if (directive.rfind("ifndef", 0) == 0) opened(windowed("!defined(" + std::string{directive.substr(6)} + ")"));
        else if (directive.rfind("if", 0) == 0) opened(windowed(directive.substr(2)));
        else if (!open.empty() && directive.rfind("elif", 0) == 0) {
            const std::optional<bool> condition = windowed(directive.substr(4));
            Branch& one = open.back();

            one.live = one.outer && !one.taken && condition != false;
            one.taken = one.taken || condition == true;
        } else if (!open.empty() && directive.rfind("else", 0) == 0) {
            Branch& one = open.back();

            one.live = one.outer && !one.taken;
            one.taken = true;
        } else if (!open.empty() && directive.rfind("endif", 0) == 0) {
            open.pop_back();
        }

        made.push_back(open.empty() || open.back().live);
    }

    return made;
}

// The arguments of a call whose opening bracket is at `at`, split at the commas of the top level,
// and where the call ends.
std::vector<std::string> arguments(const std::string& code, std::size_t at, std::size_t& end) {
    std::vector<std::string> made{std::string{}};

    int depth = 0;

    for (end = at; end < code.size(); ++end) {
        const char one = code[end];

        if (one == '(' || one == '{' || one == '[') {
            if (depth++ > 0) made.back() += one;

            continue;
        }

        if (one == ')' || one == '}' || one == ']') {
            if (--depth == 0) break;

            made.back() += one;

            continue;
        }

        if (one == ',' && depth == 1) made.emplace_back();
        else made.back() += one;
    }

    return made;
}

// Which arguments of a `std::filesystem` call are paths that reach the system, by the function's
// name and the number of its arguments; nothing for a call that does not reach it (a status asked
// about, a path taken apart). A symlink's target is text stored in the link, not a path the system
// opens, so only the link's own path counts.
std::vector<std::size_t> reaching(std::string_view name, std::size_t many) {
    for (const char* one : {"exists", "is_directory", "is_regular_file", "is_symlink"})
        if (name == one) return many == 2 ? std::vector<std::size_t>{0} : std::vector<std::size_t>{};

    for (const char* one : {"equivalent", "rename", "create_hard_link", "copy", "copy_file"})
        if (name == one) return {0, 1};

    for (const char* one : {"create_symlink", "create_directory_symlink"})
        if (name == one) return {1};

    for (const char* one : {"status", "symlink_status", "file_size", "read_symlink", "space", "canonical", "weakly_canonical",
                            "remove", "remove_all", "create_directory", "create_directories", "permissions", "is_empty",
                            "hard_link_count", "last_write_time", "resize_file", "directory_iterator",
                            "recursive_directory_iterator"})
        if (name == one) return {0};

    return {};
}

}

// The code of the disk hands every path to `std::filesystem` through `long_form`, so that on
// Windows a path beyond 260 characters works whatever the manifest and the registry say. A call
// that reaches the system with a path given as it is passes on Linux and on a short path, and
// breaks only deep in a real tree on Windows; this trial finds it where it is written. Code that is
// never compiled on Windows (the POSIX branches) is left out, and so are calls that do not reach
// the system.
TRIAL("Names: on Windows the code of the disk gives std::filesystem every path through long_form") {
    std::vector<std::string> bad;

    for (const auto& [name, where] : sources()) {
        if (name.rfind("tal/src/platform/", 0) != 0) continue;

        const std::string code = split(slurped(where)).code;
        const std::vector<bool> live = on_windows(code);

        for (const std::string_view spelled : {"stood::", "std::filesystem::"}) {
            std::size_t line = 1;
            std::size_t counted = 0;

            for (std::size_t at = code.find(spelled); at != std::string::npos; at = code.find(spelled, at + 1)) {
                line += static_cast<std::size_t>(std::count(code.begin() + static_cast<std::ptrdiff_t>(counted),
                                                            code.begin() + static_cast<std::ptrdiff_t>(at), '\n'));
                counted = at;

                std::size_t upto = at + spelled.size();

                while (upto < code.size() && wordy(code[upto])) ++upto;

                const std::string called = code.substr(at + spelled.size(), upto - at - spelled.size());

                while (upto < code.size() && code[upto] == ' ') ++upto;

                // An object made on the spot (`stood::directory_iterator at{...}`) is a call too.
                if (upto < code.size() && wordy(code[upto])) {
                    while (upto < code.size() && wordy(code[upto])) ++upto;

                    while (upto < code.size() && code[upto] == ' ') ++upto;
                }

                if (upto >= code.size() || (code[upto] != '(' && code[upto] != '{')) continue;

                if (line >= live.size() || !live[line]) continue;

                std::size_t end = 0;

                const std::vector<std::string> given = arguments(code, upto, end);

                for (const std::size_t which : reaching(called, given.size())) {
                    std::string_view one = which < given.size() ? std::string_view{given[which]} : std::string_view{};

                    while (!one.empty() && one.front() == ' ') one.remove_prefix(1);

                    if (one.rfind("long_form(", 0) != 0 && one.rfind("core::long_form(", 0) != 0)
                        bad.push_back("  " + name + ":" + std::to_string(line) + ": " + std::string{spelled} + called);
                }
            }
        }
    }

    if (!bad.empty()) {
        std::string said = "std::filesystem calls that reach the system with a path not given through long_form:";

        for (const std::string& one : bad) said += '\n' + one;

        throw ::tal::testing::Failed{__FILE__, __LINE__, said};
    }
}

// The reading of `#if` directives keeps a branch in unless it surely is not compiled on Windows.
TRIAL("Names: the Windows branches are told from the POSIX ones") {
    const std::vector<bool> live = on_windows("a\n"
                                              "#ifdef _WIN32\n"
                                              "b\n"
                                              "#else\n"
                                              "c\n"
                                              "#endif\n"
                                              "#if defined(TALCITE_LINUX_FS)\n"
                                              "d\n"
                                              "#elif defined(SOMETHING)\n"
                                              "e\n"
                                              "#else\n"
                                              "f\n"
                                              "#endif\n"
                                              "#if !defined(_WIN32) && !defined(TALCITE_GENERIC_POSIX)\n"
                                              "g\n"
                                              "#endif\n");

    SAME(live.size(), std::size_t{17});

    if (live.size() == 17) {
        OUGHT(live[1] && live[3] && !live[5]);
        OUGHT(!live[8] && live[10] && live[12]);
        OUGHT(!live[15]);
    }
}
