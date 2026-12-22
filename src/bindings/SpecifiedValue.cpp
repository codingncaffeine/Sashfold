#include "bindings/SpecifiedValue.h"

#include "css/ColorSpaces.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace sashfold::bindings {

namespace {

using css::ComponentValue;
using css::Token;

std::string lower(std::string_view text)
{
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

// A number in at most six significant digits, never with an exponent.
std::string number_text(double value)
{
    if (value == 0)
        return "0";
    char text[64];
    std::snprintf(text, sizeof text, "%.6g", value);
    std::string out = text;
    if (out.find('e') != std::string::npos) {
        std::snprintf(text, sizeof text, "%.6f", value);
        out = text;
        while (out.find('.') != std::string::npos && (out.back() == '0' || out.back() == '.')) {
            bool const dot = out.back() == '.';
            out.pop_back();
            if (dot)
                break;
        }
    }
    return out == "-0" ? "0" : out;
}

// One node of a calculation tree (css-values-4 §10.9).
struct Node {
    enum class Kind { Leaf, Sum, Product, Negate, Invert, Call };
    Kind kind = Kind::Leaf;
    double value = 0;
    std::string unit; // Leaf: empty for a number, "%" for a percentage
    std::string name; // Call: the function
    std::string prefix; // Call: a keyword before the arguments (round's strategy)
    std::vector<Node> children;

    bool leaf() const { return kind == Kind::Leaf; }
    bool number() const { return kind == Kind::Leaf && unit.empty(); }
};

Node leaf(double value, std::string unit = {})
{
    Node node;
    node.value = value;
    node.unit = std::move(unit);
    return node;
}

// A unit as its canonical one and the factor that takes a value there
// (css-values-4 §6.2, §7); a relative unit is its own.
std::optional<std::pair<std::string, double>> canonical_unit(std::string const& unit)
{
    static constexpr std::pair<std::string_view, std::pair<std::string_view, double>> absolute[] = {
        { "px", { "px", 1 } }, { "in", { "px", 96 } }, { "cm", { "px", 96 / 2.54 } }, { "mm", { "px", 96 / 25.4 } },
        { "q", { "px", 96 / 101.6 } }, { "pt", { "px", 96.0 / 72 } }, { "pc", { "px", 16 } },
        { "deg", { "deg", 1 } }, { "grad", { "deg", 0.9 } }, { "rad", { "deg", 180 / 3.14159265358979323846 } }, { "turn", { "deg", 360 } },
        { "s", { "s", 1 } }, { "ms", { "s", 0.001 } }, { "hz", { "hz", 1 } }, { "khz", { "hz", 1000 } },
        { "dppx", { "dppx", 1 } }, { "x", { "dppx", 1 } }, { "dpi", { "dppx", 1.0 / 96 } }, { "dpcm", { "dppx", 2.54 / 96 } },
    };
    for (auto const& [from, to] : absolute) {
        if (unit == from)
            return std::pair(std::string(to.first), to.second);
    }
    static constexpr std::string_view relative[] = { "em", "rem", "ex", "rex", "cap", "rcap", "ch", "rch", "ic", "ric", "lh", "rlh",
        "vw", "vh", "vi", "vb", "vmin", "vmax", "svw", "svh", "svi", "svb", "svmin", "svmax", "lvw", "lvh", "lvi", "lvb", "lvmin", "lvmax",
        "dvw", "dvh", "dvi", "dvb", "dvmin", "dvmax", "cqw", "cqh", "cqi", "cqb", "cqmin", "cqmax", "fr" };
    if (std::find(std::begin(relative), std::end(relative), unit) != std::end(relative))
        return std::pair(unit, 1.0);
    return std::nullopt;
}

std::vector<ComponentValue const*> significant(std::vector<ComponentValue> const& values)
{
    std::vector<ComponentValue const*> out;
    for (ComponentValue const& value : values) {
        if (!value.is_token(Token::Type::Whitespace))
            out.push_back(&value);
    }
    return out;
}

class Reader {
public:
    explicit Reader(std::vector<ComponentValue const*> items)
        : m_items(std::move(items))
    {
    }

    std::optional<Node> whole()
    {
        std::optional<Node> node = sum();
        if (!node || m_at != m_items.size())
            return std::nullopt;
        return node;
    }

private:
    bool delim(char32_t c) const { return m_at < m_items.size() && m_items[m_at]->is_token(Token::Type::Delim) && m_items[m_at]->token().delim == c; }

    std::optional<Node> sum()
    {
        std::optional<Node> first = product();
        if (!first)
            return std::nullopt;
        if (!delim('+') && !delim('-'))
            return first;
        Node out;
        out.kind = Node::Kind::Sum;
        out.children.push_back(std::move(*first));
        while (delim('+') || delim('-')) {
            bool const minus = delim('-');
            ++m_at;
            std::optional<Node> next = product();
            if (!next)
                return std::nullopt;
            if (minus) {
                Node negated;
                negated.kind = Node::Kind::Negate;
                negated.children.push_back(std::move(*next));
                out.children.push_back(std::move(negated));
            } else {
                out.children.push_back(std::move(*next));
            }
        }
        return out;
    }

    std::optional<Node> product()
    {
        std::optional<Node> first = unit();
        if (!first)
            return std::nullopt;
        if (!delim('*') && !delim('/'))
            return first;
        Node out;
        out.kind = Node::Kind::Product;
        out.children.push_back(std::move(*first));
        while (delim('*') || delim('/')) {
            bool const over = delim('/');
            ++m_at;
            std::optional<Node> next = unit();
            if (!next)
                return std::nullopt;
            if (over) {
                Node inverted;
                inverted.kind = Node::Kind::Invert;
                inverted.children.push_back(std::move(*next));
                out.children.push_back(std::move(inverted));
            } else {
                out.children.push_back(std::move(*next));
            }
        }
        return out;
    }

    std::optional<Node> unit()
    {
        if (m_at >= m_items.size())
            return std::nullopt;
        ComponentValue const& value = *m_items[m_at++];
        if (value.is_block()) {
            if (value.block().open != Token::Type::OpenParen)
                return std::nullopt;
            return Reader(significant(value.block().values)).whole();
        }
        if (value.is_function()) {
            std::string const name = lower(value.function().name);
            if (name == "calc")
                return Reader(significant(value.function().values)).whole();
            if (!is_math_function(name))
                return std::nullopt;
            Node call;
            call.kind = Node::Kind::Call;
            call.name = name;
            std::vector<std::vector<ComponentValue const*>> arguments(1);
            for (ComponentValue const* item : significant(value.function().values)) {
                if (item->is_token(Token::Type::Comma))
                    arguments.emplace_back();
                else
                    arguments.back().push_back(item);
            }
            std::size_t from = 0;
            if (name == "round" && arguments.size() > 1 && arguments[0].size() == 1 && arguments[0][0]->is_token(Token::Type::Ident)) {
                call.prefix = lower(arguments[0][0]->token().value);
                from = 1;
            }
            for (std::size_t i = from; i < arguments.size(); ++i) {
                std::optional<Node> argument = Reader(arguments[i]).whole();
                if (!argument)
                    return std::nullopt;
                call.children.push_back(std::move(*argument));
            }
            return call;
        }
        Token const& token = value.token();
        if (token.type == Token::Type::Number)
            return leaf(token.numeric_value);
        if (token.type == Token::Type::Percentage)
            return leaf(token.numeric_value, "%");
        if (token.type == Token::Type::Dimension) {
            std::optional<std::pair<std::string, double>> const to = canonical_unit(lower(token.unit));
            if (!to)
                return std::nullopt;
            return leaf(token.numeric_value * to->second, to->first);
        }
        if (token.type == Token::Type::Ident) {
            std::string const word = lower(token.value);
            if (word == "pi")
                return leaf(3.14159265358979323846);
            if (word == "e")
                return leaf(2.71828182845904523536);
        }
        return std::nullopt;
    }

    std::vector<ComponentValue const*> m_items;
    std::size_t m_at = 0;
};

Node simplify(Node node)
{
    for (Node& child : node.children)
        child = simplify(std::move(child));
    switch (node.kind) {
    case Node::Kind::Leaf:
        return node;
    case Node::Kind::Negate: {
        Node& child = node.children[0];
        if (child.leaf()) {
            child.value = -child.value;
            return std::move(child);
        }
        if (child.kind == Node::Kind::Negate)
            return std::move(child.children[0]);
        if (child.kind == Node::Kind::Sum && std::all_of(child.children.begin(), child.children.end(), [](Node const& n) { return n.leaf(); })) {
            for (Node& term : child.children)
                term.value = -term.value;
            return std::move(child);
        }
        return node;
    }
    case Node::Kind::Invert: {
        Node& child = node.children[0];
        if (child.number() && child.value != 0)
            return leaf(1 / child.value);
        if (child.kind == Node::Kind::Invert)
            return std::move(child.children[0]);
        return node;
    }
    case Node::Kind::Sum: {
        std::vector<Node> terms;
        std::function<void(Node&&)> const add = [&](Node&& term) {
            if (term.kind == Node::Kind::Sum) {
                for (Node& inner : term.children)
                    add(std::move(inner));
                return;
            }
            if (term.leaf()) {
                for (Node& have : terms) {
                    if (have.leaf() && have.unit == term.unit) {
                        have.value += term.value;
                        return;
                    }
                }
            }
            terms.push_back(std::move(term));
        };
        for (Node& child : node.children)
            add(std::move(child));
        if (terms.size() == 1)
            return std::move(terms[0]);
        node.children = std::move(terms);
        return node;
    }
    case Node::Kind::Product: {
        double factor = 1;
        std::vector<Node> rest;
        std::function<void(Node&&)> const add = [&](Node&& term) {
            if (term.kind == Node::Kind::Product) {
                for (Node& inner : term.children)
                    add(std::move(inner));
            } else if (term.number()) {
                factor *= term.value;
            } else {
                rest.push_back(std::move(term));
            }
        };
        for (Node& child : node.children)
            add(std::move(child));
        if (rest.empty())
            return leaf(factor);
        if (rest.size() == 1 && rest[0].leaf()) {
            rest[0].value *= factor;
            return std::move(rest[0]);
        }
        if (rest.size() == 1 && rest[0].kind == Node::Kind::Sum
            && std::all_of(rest[0].children.begin(), rest[0].children.end(), [](Node const& n) { return n.leaf(); })) {
            for (Node& term : rest[0].children)
                term.value *= factor;
            return std::move(rest[0]);
        }
        node.children.clear();
        if (factor != 1)
            node.children.push_back(leaf(factor));
        for (Node& term : rest)
            node.children.push_back(std::move(term));
        if (node.children.size() == 1 && node.children[0].kind != Node::Kind::Invert)
            return std::move(node.children[0]);
        return node;
    }
    case Node::Kind::Call: {
        // min(), max() and clamp() of values in one unit that needs
        // nothing else to compare come to one of them.
        bool const foldable = !node.children.empty() && std::all_of(node.children.begin(), node.children.end(), [&](Node const& n) {
            return n.leaf() && n.unit == node.children[0].unit && (n.unit.empty() || n.unit == "px" || n.unit == "deg" || n.unit == "s");
        });
        if (foldable && (node.name == "min" || node.name == "max")) {
            Node best = node.children[0];
            for (Node const& child : node.children) {
                if (node.name == "min" ? child.value < best.value : child.value > best.value)
                    best = child;
            }
            return best;
        }
        if (foldable && node.name == "clamp" && node.children.size() == 3) {
            Node out = node.children[1];
            out.value = std::max(node.children[0].value, std::min(node.children[1].value, node.children[2].value));
            return out;
        }
        return node;
    }
    }
    return node;
}

std::string write(Node const& node, bool nested);

// The terms of a sum in their order (§10.13): a number, a percentage, the
// dimensions by their units, then the rest as they stand.
std::string write_sum(Node const& node)
{
    std::vector<Node const*> order;
    for (Node const& child : node.children)
        order.push_back(&child);
    auto const rank = [](Node const* n) { return !n->leaf() ? 3 : n->unit.empty() ? 0 : n->unit == "%" ? 1 : 2; };
    std::stable_sort(order.begin(), order.end(), [&](Node const* a, Node const* b) {
        int const ra = rank(a);
        int const rb = rank(b);
        if (ra != rb)
            return ra < rb;
        return ra == 2 && a->unit < b->unit;
    });
    std::string out;
    for (std::size_t i = 0; i < order.size(); ++i) {
        Node const& child = *order[i];
        if (i == 0) {
            out += write(child, true);
        } else if (child.leaf() && child.value < 0) {
            out += " - " + number_text(-child.value) + child.unit;
        } else if (child.kind == Node::Kind::Negate) {
            out += " - " + write(child.children[0], true);
        } else {
            out += " + " + write(child, true);
        }
    }
    return out;
}

std::string write(Node const& node, bool nested)
{
    switch (node.kind) {
    case Node::Kind::Leaf:
        return number_text(node.value) + node.unit;
    case Node::Kind::Sum:
        return nested ? "(" + write_sum(node) + ")" : write_sum(node);
    case Node::Kind::Negate:
        return "(-1 * " + write(node.children[0], true) + ")";
    case Node::Kind::Invert:
        return "(1 / " + write(node.children[0], true) + ")";
    case Node::Kind::Product: {
        std::string out;
        for (std::size_t i = 0; i < node.children.size(); ++i) {
            Node const& child = node.children[i];
            if (child.kind == Node::Kind::Invert)
                out += (i == 0 ? "1 / " : " / ") + write(child.children[0], true);
            else
                out += (i == 0 ? "" : " * ") + write(child, true);
        }
        return nested ? "(" + out + ")" : out;
    }
    case Node::Kind::Call: {
        std::string out = node.name + "(" + node.prefix;
        for (std::size_t i = 0; i < node.children.size(); ++i)
            out += (i == 0 && node.prefix.empty() ? "" : ", ") + write(node.children[i], false);
        return out + ")";
    }
    }
    return {};
}

}

bool is_math_function(std::string_view name)
{
    static constexpr std::string_view names[] = { "calc", "min", "max", "clamp", "round", "mod", "rem", "sin", "cos", "tan", "asin", "acos",
        "atan", "atan2", "pow", "sqrt", "hypot", "log", "exp", "abs", "sign" };
    std::string const word = lower(name);
    return std::find(std::begin(names), std::end(names), word) != std::end(names);
}

std::optional<std::string> math_function_text(css::FunctionValue const& call)
{
    std::string const name = lower(call.name);
    if (!is_math_function(name))
        return std::nullopt;
    ComponentValue whole;
    whole.value = call;
    std::optional<Node> read = Reader({ &whole }).whole();
    if (!read)
        return std::nullopt;
    Node const node = simplify(std::move(*read));
    if (node.kind == Node::Kind::Call)
        return write(node, false);
    return "calc(" + write(node, false) + ")";
}

namespace {

std::optional<std::string> ident(ComponentValue const* value)
{
    if (!value->is_token(Token::Type::Ident))
        return std::nullopt;
    return lower(value->token().value);
}

using Written = std::function<std::string(ComponentValue const&)>;

// A <position> after `at` (css-shapes-1 §3.2 with css-values-4 §8.3): two
// values, or four when an edge has an offset, the horizontal one first.
std::optional<std::string> position_text(std::vector<ComponentValue const*> const& items, Written const& as_written)
{
    auto const horizontal = [](std::optional<std::string> const& word) { return word == "left" || word == "right"; };
    auto const vertical = [](std::optional<std::string> const& word) { return word == "top" || word == "bottom"; };
    if (items.size() == 1) {
        std::optional<std::string> const word = ident(items[0]);
        if (vertical(word))
            return "center " + *word;
        return as_written(*items[0]) + " center";
    }
    if (items.size() == 2) {
        std::optional<std::string> const a = ident(items[0]);
        std::optional<std::string> const b = ident(items[1]);
        if (vertical(a) || horizontal(b))
            return as_written(*items[1]) + " " + as_written(*items[0]);
        return as_written(*items[0]) + " " + as_written(*items[1]);
    }
    if (items.size() == 4) {
        std::optional<std::string> const a = ident(items[0]);
        std::optional<std::string> const b = ident(items[2]);
        if (!a || !b)
            return std::nullopt;
        std::string const first = *a + " " + as_written(*items[1]);
        std::string const second = *b + " " + as_written(*items[3]);
        return vertical(a) || horizontal(b) ? second + " " + first : first + " " + second;
    }
    return std::nullopt;
}

// One to four values as the sides of a box are written: the fewest that
// say the same.
std::string fewest(std::vector<std::string> v)
{
    if (v.size() == 1)
        v.push_back(v[0]);
    if (v.size() == 2)
        v.push_back(v[0]);
    if (v.size() == 3)
        v.push_back(v[1]);
    if (v[3] != v[1])
        return v[0] + " " + v[1] + " " + v[2] + " " + v[3];
    if (v[2] != v[0])
        return v[0] + " " + v[1] + " " + v[2];
    if (v[1] != v[0])
        return v[0] + " " + v[1];
    return v[0];
}

std::vector<std::string> four(std::vector<std::string> v)
{
    if (v.size() == 1)
        v.push_back(v[0]);
    if (v.size() == 2)
        v.push_back(v[0]);
    if (v.size() == 3)
        v.push_back(v[1]);
    return v;
}

std::optional<std::string> shape_text(css::FunctionValue const& call, Written const& as_written)
{
    std::string const name = lower(call.name);
    std::vector<ComponentValue const*> const items = significant(call.values);
    auto const texts = [&](std::size_t from, std::size_t to) {
        std::vector<std::string> out;
        for (std::size_t i = from; i < to; ++i)
            out.push_back(as_written(*items[i]));
        return out;
    };
    auto const find_word = [&](std::string_view word) {
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (ident(items[i]) == word)
                return i;
        }
        return items.size();
    };
    if (name == "circle" || name == "ellipse") {
        std::size_t const at = find_word("at");
        std::string out;
        for (std::string const& radius : texts(0, at))
            out += (out.empty() ? "" : " ") + radius;
        if (at < items.size()) {
            std::optional<std::string> const position
                = position_text(std::vector<ComponentValue const*>(items.begin() + static_cast<std::ptrdiff_t>(at) + 1, items.end()), as_written);
            if (!position)
                return std::nullopt;
            out += (out.empty() ? "" : " ") + std::string("at ") + *position;
        }
        return name + "(" + out + ")";
    }
    if (name == "inset") {
        std::size_t const round = find_word("round");
        if (round == 0 || round > 4)
            return std::nullopt;
        std::string out = fewest(texts(0, round));
        if (round < items.size()) {
            std::size_t slash = items.size();
            for (std::size_t i = round + 1; i < items.size(); ++i) {
                if (items[i]->is_token(Token::Type::Delim) && items[i]->token().delim == '/')
                    slash = i;
            }
            std::vector<std::string> const across = texts(round + 1, slash);
            std::vector<std::string> const down = slash < items.size() ? texts(slash + 1, items.size()) : across;
            if (across.empty() || across.size() > 4 || down.empty() || down.size() > 4)
                return std::nullopt;
            out += " round " + fewest(across);
            if (four(across) != four(down))
                out += " / " + fewest(down);
        }
        return "inset(" + out + ")";
    }
    if (name == "polygon") {
        // The fill rule that goes without saying is left out; each vertex
        // is two values.
        std::string out;
        std::size_t i = 0;
        if (!items.empty() && items[0]->is_token(Token::Type::Ident)) {
            std::string const rule = lower(items[0]->token().value);
            if (rule != "nonzero" && rule != "evenodd")
                return std::nullopt;
            if (items.size() < 2 || !items[1]->is_token(Token::Type::Comma))
                return std::nullopt;
            if (rule == "evenodd")
                out = "evenodd, ";
            i = 2;
        }
        bool first = true;
        while (i < items.size()) {
            if (i + 1 >= items.size() || items[i]->is_token(Token::Type::Comma) || items[i + 1]->is_token(Token::Type::Comma))
                return std::nullopt;
            out += (first ? "" : ", ") + as_written(*items[i]) + " " + as_written(*items[i + 1]);
            first = false;
            i += 2;
            if (i < items.size()) {
                if (!items[i]->is_token(Token::Type::Comma))
                    return std::nullopt;
                ++i;
            }
        }
        return "polygon(" + out + ")";
    }
    return std::nullopt;
}

}

std::optional<std::string> position_value_text(std::vector<ComponentValue> const& values, Written const& as_written)
{
    return position_text(significant(values), as_written);
}

namespace {

using Items = std::vector<ComponentValue const*>;

std::string joined(Items const& items, Written const& as_written)
{
    std::string out;
    for (ComponentValue const* item : items)
        out += (out.empty() ? "" : " ") + as_written(*item);
    return out;
}

std::vector<Items> split_at_commas(Items const& items)
{
    std::vector<Items> parts(1);
    for (ComponentValue const* item : items) {
        if (item->is_token(Token::Type::Comma))
            parts.emplace_back();
        else
            parts.back().push_back(item);
    }
    return parts;
}

// `in <space> [<method> hue]` as it is written back: xyz by its other
// name, the shorter way round left unsaid.
std::string method_text(css::InterpolationMethod const& method)
{
    static constexpr std::string_view spaces[] = { "srgb", "srgb-linear", "display-p3", "a98-rgb", "prophoto-rgb", "rec2020",
        "xyz-d50", "xyz-d65", "lab", "lch", "oklab", "oklch", "hsl", "hwb" };
    static constexpr std::string_view hues[] = { "", " longer hue", " increasing hue", " decreasing hue" };
    return "in " + std::string(spaces[static_cast<std::size_t>(method.space)]) + std::string(hues[static_cast<std::size_t>(method.hue)]);
}

// One gradient function, canonical; nullopt when it is not one, or says
// nothing that is written back differently.
std::optional<std::string> gradient_text(css::FunctionValue const& call, Written const& as_written)
{
    std::string name = lower(call.name);
    std::string_view kind = name;
    if (kind.starts_with("repeating-"))
        kind.remove_prefix(10);
    if (kind != "linear-gradient" && kind != "radial-gradient" && kind != "conic-gradient")
        return std::nullopt;
    std::vector<Items> arguments = split_at_commas(significant(call.values));
    if (arguments.empty() || arguments[0].empty())
        return std::nullopt;
    Items head = arguments[0];
    std::optional<css::InterpolationMethod> method;
    for (std::size_t at = 0; at < head.size(); ++at) {
        std::size_t end = at;
        if (std::optional<css::InterpolationMethod> const found = css::parse_interpolation_method(head, end)) {
            method = found;
            head.erase(head.begin() + static_cast<std::ptrdiff_t>(at), head.begin() + static_cast<std::ptrdiff_t>(end));
            break;
        }
    }
    // What is left of the first argument is the direction or the shape when
    // it begins as one does: a length or an angle, or one of their words.
    bool configured = false;
    if (!head.empty()) {
        ComponentValue const& first = *head[0];
        std::optional<std::string> const word = ident(&first);
        configured = first.is_token(Token::Type::Dimension) || first.is_token(Token::Type::Percentage)
            || first.is_token(Token::Type::Number) || (first.is_function() && is_math_function(first.function().name))
            || word == "to" || word == "at" || word == "from" || word == "circle" || word == "ellipse" || word == "closest-side"
            || word == "closest-corner" || word == "farthest-side" || word == "farthest-corner";
    }
    bool rewritten = method.has_value();
    std::string config;
    if (configured) {
        // The shape and size, then `at` and the position.
        std::size_t at = 0;
        while (at < head.size() && ident(head[at]) != "at")
            ++at;
        Items before(head.begin(), head.begin() + static_cast<std::ptrdiff_t>(at));
        if (kind == "radial-gradient") {
            // A size says which shape it is: one length a circle, two an ellipse.
            std::size_t sizes = 0;
            for (ComponentValue const* item : before)
                sizes += item->is_token(Token::Type::Ident) ? 0u : 1u;
            Items kept;
            for (ComponentValue const* item : before) {
                std::optional<std::string> const word = ident(item);
                if ((word == "ellipse" && sizes == 2) || (word == "circle" && sizes == 1)) {
                    rewritten = true;
                    continue;
                }
                kept.push_back(item);
            }
            before = std::move(kept);
        }
        config = joined(before, as_written);
        if (at < head.size()) {
            std::optional<std::string> const position
                = position_text(Items(head.begin() + static_cast<std::ptrdiff_t>(at) + 1, head.end()), as_written);
            if (!position)
                return std::nullopt;
            std::string const written = joined(Items(head.begin() + static_cast<std::ptrdiff_t>(at) + 1, head.end()), as_written);
            rewritten = rewritten || written != *position;
            config += (config.empty() ? "" : " ") + std::string("at ") + *position;
        }
    }
    if (!rewritten)
        return std::nullopt;
    std::size_t const first_stop = configured || head.empty() ? 1 : 0;
    if (method) {
        // Left out when it is what these stops mix in anyway (css-color-4 §12.2).
        css::InterpolationMethod usual;
        for (std::size_t a = first_stop; a < arguments.size(); ++a) {
            if (!arguments[a].empty() && css::is_non_legacy_color(*arguments[a][0]))
                usual.space = css::InterpolationSpace::Oklab;
        }
        if (method->space != usual.space || method->hue != usual.hue)
            config += (config.empty() ? "" : " ") + method_text(*method);
    }
    std::string out = name + "(" + config;
    for (std::size_t a = first_stop; a < arguments.size(); ++a)
        out += (out.back() == '(' ? "" : ", ") + joined(arguments[a], as_written);
    if (first_stop == 0 && !head.empty()) {
        // (The method stood in the first stop's argument: that stop is what is left of it.)
        out = name + "(" + config + (config.empty() ? "" : ", ") + joined(head, as_written);
        for (std::size_t a = 1; a < arguments.size(); ++a)
            out += ", " + joined(arguments[a], as_written);
    }
    return out + ")";
}

}

namespace {

// A string as CSS writes one.
std::string quoted(std::string_view text)
{
    std::string out = "\"";
    for (char const c : text) {
        if (c == '"' || c == '\\')
            out += '\\';
        out += c;
    }
    return out + "\"";
}

std::optional<std::string> image_function_text(css::FunctionValue const& call, Written const& as_written);

// image-set() in its canonical form (css-images-4 §2.4): under its own
// name, each option's image (a string as the url() it stands for), its
// resolution, 1x where none was written, then its type.
std::optional<std::string> image_set_text(css::FunctionValue const& call, Written const& as_written)
{
    std::string out = "image-set(";
    for (Items const& option : split_at_commas(significant(call.values))) {
        if (option.empty())
            return std::nullopt;
        std::string image;
        std::string resolution = "1x";
        std::string type;
        for (std::size_t i = 0; i < option.size(); ++i) {
            ComponentValue const& part = *option[i];
            if (i == 0) {
                if (part.is_token(Token::Type::String) || part.is_token(Token::Type::Url)) {
                    image = "url(" + quoted(part.token().value) + ")";
                } else if (part.is_function()) {
                    std::optional<std::string> const inner = image_function_text(part.function(), as_written);
                    image = inner ? *inner : as_written(part);
                } else {
                    return std::nullopt;
                }
            } else if (part.is_function() && lower(part.function().name) == "type") {
                type = " " + as_written(part);
            } else {
                resolution = as_written(part);
            }
        }
        out += (out.back() == '(' ? "" : ", ") + image + " " + resolution + type;
    }
    return out + ")";
}

std::optional<std::string> image_function_text(css::FunctionValue const& call, Written const& as_written)
{
    std::string const name = lower(call.name);
    if (name == "image-set" || name == "-webkit-image-set")
        return image_set_text(call, as_written);
    return gradient_text(call, as_written);
}

}

std::optional<std::string> image_list_text(std::vector<ComponentValue> const& values, Written const& as_written)
{
    std::vector<Items> const layers = split_at_commas(significant(values));
    std::string out;
    bool rewritten = false;
    for (Items const& layer : layers) {
        std::string text;
        if (layer.size() == 1 && layer[0]->is_function()) {
            if (std::optional<std::string> const canonical = image_function_text(layer[0]->function(), as_written)) {
                text = *canonical;
                rewritten = true;
            }
        }
        if (text.empty())
            text = joined(layer, as_written);
        out += (out.empty() ? "" : ", ") + text;
    }
    return rewritten ? std::optional(out) : std::nullopt;
}

std::optional<std::string> basic_shape_value_text(std::vector<ComponentValue> const& values, Written const& as_written)
{
    std::vector<ComponentValue const*> const items = significant(values);
    std::string shape;
    std::string box;
    for (ComponentValue const* item : items) {
        if (item->is_function() && shape.empty()) {
            std::optional<std::string> const text = shape_text(item->function(), as_written);
            if (!text)
                return std::nullopt;
            shape = *text;
        } else if (item->is_token(Token::Type::Ident) && box.empty()) {
            box = lower(item->token().value);
        } else {
            return std::nullopt;
        }
    }
    if (shape.empty())
        return std::nullopt;
    return box.empty() ? shape : shape + " " + box;
}

}
