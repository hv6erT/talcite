#include "placed.hpp"

namespace tal {

// What is wrong with a text (`why`) at its place, as the readers of JSON, XML and style sheets say
// it: "line 3, column 7: a value is missing".
std::string placed_said(std::size_t line, std::size_t column, std::string_view why) {
    return "line " + std::to_string(line) + ", column " + std::to_string(column) + ": " + std::string{why};
}

}
