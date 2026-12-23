#pragma once

// Counter styles (css-counter-styles-3): how a counter's value is written,
// for a list item's marker and for counter() and counters(). A style is one
// of the predefined ones (§6, §7), one an @counter-style rule defines (§3),
// or the anonymous one symbols() makes (§5.2).

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sashfold::css {

struct ComponentValue;
struct Declaration;

// The line the text is on, for the two styles whose sign follows it: a
// disclosure triangle points along the line when closed and across it when
// open (§6.4).
struct CounterFlow {
    bool rtl = false;
    enum class Lines : std::uint8_t { Horizontal, VerticalRl, VerticalLr };
    Lines lines = Lines::Horizontal;
};

// A counter style with nothing left to look up: what its rule said, what it
// took from the style it extends, and the style to fall back to, found.
struct CounterStyle {
    enum class Algorithm : std::uint8_t {
        Cyclic,
        Numeric,
        Alphabetic,
        Symbolic,
        Additive,
        Fixed,
        // §7.1, the longhand East Asian styles, and §7.2.
        SimpChineseInformal,
        SimpChineseFormal,
        TradChineseInformal,
        TradChineseFormal,
        JapaneseInformal,
        JapaneseFormal,
        KoreanHangulFormal,
        KoreanHanjaInformal,
        KoreanHanjaFormal,
        EthiopicNumeric,
        // §6.1's hebrew, carried on past its 10,999: the thousands written
        // as a numeral of their own with a geresh after it.
        Hebrew,
        // §6.4: one sign, which the line's direction turns.
        DisclosureClosed,
        DisclosureOpen,
    };
    static constexpr long long infinite_low = INT64_MIN;
    static constexpr long long infinite_high = INT64_MAX;

    std::string name; // empty for the style symbols() makes
    Algorithm algorithm = Algorithm::Symbolic;
    int first_symbol = 1; // fixed: the value its first symbol writes
    std::vector<std::string> symbols; // UTF-8; a picture is the empty string
    std::vector<std::pair<int, std::string>> additive_symbols; // heaviest first
    std::string negative_prefix = "-";
    std::string negative_suffix;
    std::string prefix;
    std::string suffix = ". ";
    bool range_auto = true;
    std::vector<std::pair<long long, long long>> ranges; // when not auto
    int pad_length = 0;
    std::string pad_symbol;
    std::shared_ptr<CounterStyle const> fallback; // none: decimal
    // The marker is one of the built-in signs (disc, circle, square, the
    // disclosure pair by those names), which a list item draws as a sign
    // and not as text.
    bool sign = false;
    // Everything above written out, the fallback's with it: two styles
    // write every value alike when these are equal.
    std::string signature;

    void sign_off();
};

// The value as the style writes it, without the style's prefix and suffix
// (§2, "generate a counter representation"). No style: decimal.
std::string counter_text(CounterStyle const* style, long long value, CounterFlow flow = {});

// A predefined style by its name in lower case; null for a name that is
// none.
std::shared_ptr<CounterStyle const> predefined_counter_style(std::string_view name);

// An @counter-style rule as written: a descriptor is present when the rule
// holds a valid declaration of it.
struct CounterStyleRule {
    enum class System : std::uint8_t { Cyclic, Numeric, Alphabetic, Symbolic, Additive, Fixed, Extends };
    struct Range {
        bool automatic = true;
        std::vector<std::pair<long long, long long>> bounds;
    };
    std::string name;
    System system = System::Symbolic;
    int first_symbol = 1;
    std::string extends;
    std::optional<std::vector<std::string>> symbols;
    std::optional<std::vector<std::pair<int, std::string>>> additive_symbols;
    std::optional<std::pair<std::string, std::string>> negative;
    std::optional<std::string> prefix;
    std::optional<std::string> suffix;
    std::optional<Range> range;
    std::optional<std::pair<int, std::string>> pad;
    std::optional<std::string> fallback;

    // Whether the rule defines a counter style (§3.1): the symbols its
    // system needs, and none for one that extends.
    bool defines_a_style() const;
};

// A number in a descriptor, which may be a calc(): what reads it.
using CounterNumberReader = std::function<std::optional<double>(ComponentValue const&)>;
// A value this file does not write itself (a picture), as CSS text.
using CounterValueWriter = std::function<std::string(ComponentValue const&)>;

// Whether the name may be an @counter-style rule's (§3: a custom
// identifier that is not none, nor one of the names that cannot be
// redefined), or one a descriptor or a property refers to (`in_rule`
// false: any custom identifier but none).
bool counter_style_name_is_valid(std::string_view name, bool in_rule);
// A name as it is kept: a predefined style's in lower case whatever case
// it was written in, any other as written (§3, names are case-sensitive).
std::string counter_style_name(std::string_view written);

// One descriptor of an @counter-style rule, in canonical text; nullopt for
// a value the descriptor does not take, or for a name that is no
// descriptor. `name` in lower case.
std::optional<std::string> counter_style_descriptor_text(std::string_view name, std::vector<ComponentValue> const& value,
    CounterNumberReader const& number = {}, CounterValueWriter const& write = {});

// The rule a name and a block's declarations make: the last valid
// declaration of each descriptor. nullopt for a name no rule may have.
std::optional<CounterStyleRule> counter_style_rule(std::vector<ComponentValue> const& prelude,
    std::vector<Declaration> const& declarations, CounterNumberReader const& number = {});

// Whether a rule whose system descriptor reads `before` may have it set to
// `after` (§3.9, the system setter changes no algorithm), and whether one of
// that system may hold `symbols` or `additive-symbols` of this value.
bool counter_style_system_keeps_algorithm(std::vector<ComponentValue> const& before, std::vector<ComponentValue> const& after);
bool counter_style_symbols_fit(std::vector<ComponentValue> const* system, std::string_view descriptor,
    std::vector<ComponentValue> const& value);

// What symbols() holds (§5.2), as the style it makes and as CSS text;
// nullopt when it is not valid.
struct SymbolsFunction {
    std::shared_ptr<CounterStyle const> style;
    std::string text;
};
std::optional<SymbolsFunction> symbols_function(std::vector<ComponentValue> const& arguments);

// One tree's rules by name (the cascade's winners, each defining a style),
// and the tree outside it: a name is looked up from the tree of the sheet
// that wrote it outward, then among the predefined styles (css-scoping-1
// §3.5).
struct CounterStyleScope {
    std::unordered_map<std::string, CounterStyleRule> const* rules = nullptr;
    CounterStyleScope const* outer = nullptr;
};

// Finds names for one pass over a document, each rule's style made once.
class CounterStyleFinder {
public:
    // The style a name written in `scope` stands for; null when nothing
    // defines it (the value is then written in decimal).
    std::shared_ptr<CounterStyle const> find(CounterStyleScope const* scope, std::string const& name);

private:
    struct Found {
        CounterStyleRule const* rule = nullptr;
        CounterStyleScope const* scope = nullptr;
    };
    static Found rule_named(CounterStyleScope const* scope, std::string const& name);
    std::shared_ptr<CounterStyle const> make(Found found, std::vector<CounterStyleRule const*>& making, bool& cut);
    std::shared_ptr<CounterStyle const> named(CounterStyleScope const* scope, std::string const& name,
        std::vector<CounterStyleRule const*>& making, bool& cut);

    std::unordered_map<CounterStyleRule const*, std::shared_ptr<CounterStyle const>> m_made;
};

// list-style-type's value, and the style counter() names: a counter style
// by name (found where the declaration stood, or not found), the style
// symbols() makes, a string that is the whole marker, or none. Small enough
// to copy with a style: one shared value.
class ListStyleType {
public:
    enum class Kind : std::uint8_t { Style, String, None };

    ListStyleType() = default; // disc
    static ListStyleType none();
    static ListStyleType string(std::string text);
    // `name` as kept (counter_style_name); `style` null for a name nothing defines.
    static ListStyleType named(std::string name, std::shared_ptr<CounterStyle const> style);
    static ListStyleType symbols(SymbolsFunction made);
    static ListStyleType decimal();

    Kind kind() const { return m_value ? m_value->kind : Kind::Style; }
    bool is_none() const { return kind() == Kind::None; }
    // The style, for Kind::Style; null when the name finds none.
    CounterStyle const* style() const;
    // One of the built-in signs.
    bool is_sign() const;
    bool is_disclosure() const;
    // The name, the string, or symbols() written out.
    std::string_view text() const;
    // The computed value as CSS writes it.
    std::string css_text() const;

    bool operator==(ListStyleType const& other) const;

private:
    struct Value {
        Kind kind = Kind::Style;
        bool anonymous = false; // symbols()
        std::string text; // the name, the string, or symbols() written out
        std::shared_ptr<CounterStyle const> style;
    };
    explicit ListStyleType(std::shared_ptr<Value const> value)
        : m_value(std::move(value))
    {
    }
    std::shared_ptr<Value const> m_value; // null: disc
};

// A counter's value as counter() writes it in the style: no prefix and no
// suffix. Empty for none; a string stands for itself.
std::string format_counter(long long value, ListStyleType const& style, CounterFlow flow = {});
// The text of a list item's marker (css-lists-3 §3.2): the value between
// the style's prefix and suffix, or the string. Empty for none.
std::string marker_string(long long value, ListStyleType const& style, CounterFlow flow = {});

// An identifier as CSSOM §2.1 serializes one.
std::string serialize_identifier(std::string_view text);

}
