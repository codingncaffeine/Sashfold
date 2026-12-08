// The specification's script format (interpreter/README.md, "Scripts"):
// commands, actions, constants and result patterns, with text modules
// encoded by WastModule.cpp.

#include "Wast.h"
#include "WastInternal.h"

namespace sashfold::wast {

using namespace detail;

namespace {

using Kind = Token::Kind;

class ScriptParser {
public:
    explicit ScriptParser(const Lexed& lx)
        : lx_(lx)
        , t_(lx.tokens)
    {
    }

    Script run()
    {
        Script s;
        // A script may be one module written as its bare fields.
        if (cur().kind == Kind::LParen && at(1).kind == Kind::Atom && is_module_field(at(1).text)) {
            Command c;
            c.line = cur().line;
            c.kind = Command::Kind::Module;
            c.module.line = c.line;
            c.module.bytes = encode_module(lx_, 0, t_.size() - 1);
            s.commands.push_back(std::move(c));
            return s;
        }
        while (cur().kind != Kind::Eof)
            s.commands.push_back(command());
        return s;
    }

private:
    static bool is_module_field(std::string_view kw)
    {
        return kw == "type" || kw == "rec" || kw == "import" || kw == "func" || kw == "table" || kw == "memory" || kw == "global" || kw == "tag" || kw == "export" || kw == "start" || kw == "elem" || kw == "data";
    }

    [[noreturn]] void fail_at(const Token& t, std::string msg) const
    {
        throw ParseError{ std::move(msg), t.line, t.column };
    }
    [[noreturn]] void fail(std::string msg) const { fail_at(cur(), std::move(msg)); }

    const Token& cur() const { return t_[pos_]; }
    const Token& at(std::size_t k) const { return t_[std::min(k, t_.size() - 1)]; }
    bool is_atom(std::string_view s) const { return cur().kind == Kind::Atom && cur().text == s; }
    bool at_group(std::string_view kw) const
    {
        return cur().kind == Kind::LParen && at(pos_ + 1).kind == Kind::Atom && at(pos_ + 1).text == kw;
    }
    void expect_lparen()
    {
        if (cur().kind != Kind::LParen)
            fail("unexpected token");
        ++pos_;
    }
    void expect_rparen()
    {
        if (cur().kind != Kind::RParen)
            fail("unexpected token");
        ++pos_;
    }
    std::optional<std::string> opt_id()
    {
        if (cur().kind == Kind::Id)
            return t_[pos_++].text;
        return std::nullopt;
    }
    std::string string_tok()
    {
        if (cur().kind != Kind::String)
            fail("unexpected token");
        return t_[pos_++].text;
    }
    std::string atom()
    {
        if (cur().kind != Kind::Atom)
            fail("unexpected token");
        return t_[pos_++].text;
    }

    // `(module ...)` in any of its script forms; pos_ at the `(`.
    ModuleSource module()
    {
        ModuleSource ms;
        ms.line = cur().line;
        std::size_t close = lx_.match[pos_];
        pos_ += 2;
        if (is_atom("definition")) {
            ms.is_definition = true;
            ++pos_;
        }
        ms.name = opt_id();
        if (is_atom("binary")) {
            ++pos_;
            ms.kind = ModuleSource::Kind::Binary;
            while (cur().kind == Kind::String) {
                const std::string& s = t_[pos_++].text;
                ms.bytes.insert(ms.bytes.end(), s.begin(), s.end());
            }
            expect_rparen();
        } else if (is_atom("quote")) {
            ++pos_;
            ms.kind = ModuleSource::Kind::Quote;
            while (cur().kind == Kind::String)
                ms.quote += t_[pos_++].text;
            expect_rparen();
        } else {
            ms.kind = ModuleSource::Kind::Text;
            ms.bytes = encode_module(lx_, pos_, close);
            pos_ = close + 1;
        }
        return ms;
    }

    static void put_le(std::uint8_t* dst, std::uint64_t v, int bytes)
    {
        for (int i = 0; i < bytes; ++i)
            dst[i] = static_cast<std::uint8_t>(v >> (8 * i));
    }

    std::uint64_t int_lit(int bits)
    {
        const Token& tok = cur();
        auto v = parse_int(atom(), bits);
        if (!v)
            fail_at(tok, "constant out of range");
        return *v;
    }

    // A float literal or, in an expectation, a NaN pattern.
    void float_lit(int bits, bool expected, std::uint64_t& out, Value::Nan& nan)
    {
        const Token& tok = cur();
        std::string s = atom();
        nan = Value::Nan::None;
        if (expected && s == "nan:canonical") {
            nan = Value::Nan::Canonical;
            out = bits == 32 ? 0x7fc00000u : 0x7ff8000000000000ull;
            return;
        }
        if (expected && s == "nan:arithmetic") {
            nan = Value::Nan::Arithmetic;
            out = bits == 32 ? 0x7fc00000u : 0x7ff8000000000000ull;
            return;
        }
        std::optional<std::uint64_t> v;
        if (bits == 32) {
            if (auto f = parse_f32(s))
                v = *f;
        } else {
            v = parse_f64(s);
        }
        if (!v)
            fail_at(tok, "constant out of range");
        out = *v;
    }

    Value value(bool expected)
    {
        Value v;
        expect_lparen();
        const Token& head = cur();
        std::string kw = atom();
        if (kw == "i32.const") {
            v.kind = Value::Kind::I32;
            v.bits = int_lit(32);
        } else if (kw == "i64.const") {
            v.kind = Value::Kind::I64;
            v.bits = int_lit(64);
        } else if (kw == "f32.const") {
            v.kind = Value::Kind::F32;
            float_lit(32, expected, v.bits, v.nan);
        } else if (kw == "f64.const") {
            v.kind = Value::Kind::F64;
            float_lit(64, expected, v.bits, v.nan);
        } else if (kw == "v128.const") {
            v.kind = Value::Kind::V128;
            std::string shape = atom();
            int lanes, bytes;
            bool is_float = false;
            if (shape == "i8x16")
                lanes = 16, bytes = 1;
            else if (shape == "i16x8")
                lanes = 8, bytes = 2;
            else if (shape == "i32x4")
                lanes = 4, bytes = 4;
            else if (shape == "i64x2")
                lanes = 2, bytes = 8;
            else if (shape == "f32x4")
                lanes = 4, bytes = 4, is_float = true;
            else if (shape == "f64x2")
                lanes = 2, bytes = 8, is_float = true;
            else
                fail_at(head, "unknown vector shape");
            v.lane_shape = std::string(is_float ? "f" : "i") + std::to_string(bytes * 8);
            std::vector<Value::Nan> nans;
            bool any_nan = false;
            for (int i = 0; i < lanes; ++i) {
                std::uint64_t bits = 0;
                Value::Nan nan = Value::Nan::None;
                if (is_float)
                    float_lit(bytes * 8, expected, bits, nan);
                else
                    bits = int_lit(bytes * 8);
                put_le(v.v128 + i * bytes, bits, bytes);
                nans.push_back(nan);
                if (nan != Value::Nan::None)
                    any_nan = true;
            }
            if (any_nan)
                v.lane_nans = std::move(nans);
        } else if (kw == "ref.null") {
            if (cur().kind == Kind::Atom) {
                v.kind = Value::Kind::RefNull;
                v.heap_type = atom();
            } else if (cur().kind == Kind::Id) {
                v.kind = Value::Kind::RefNull;
                v.heap_type = "$" + t_[pos_++].text;
            } else {
                v.kind = Value::Kind::RefNullAny;
            }
        } else if (kw == "ref.extern" || kw == "ref.host") {
            v.kind = kw == "ref.extern" ? Value::Kind::RefExtern : Value::Kind::RefHost;
            if (cur().kind == Kind::Atom) {
                const Token& tok = cur();
                auto n = parse_nat(atom(), UINT32_MAX);
                if (!n)
                    fail_at(tok, "constant out of range");
                v.has_payload = true;
                v.payload = static_cast<std::uint32_t>(*n);
            } else if (kw == "ref.host" || !expected) {
                fail("unexpected token");
            }
        } else if (expected && kw == "ref.func") {
            v.kind = Value::Kind::RefFunc;
        } else if (expected && kw == "ref.any") {
            v.kind = Value::Kind::RefAny;
        } else if (expected && kw == "ref.eq") {
            v.kind = Value::Kind::RefEq;
        } else if (expected && kw == "ref.i31") {
            v.kind = Value::Kind::RefI31;
        } else if (expected && kw == "ref.struct") {
            v.kind = Value::Kind::RefStruct;
        } else if (expected && kw == "ref.array") {
            v.kind = Value::Kind::RefArray;
        } else if (expected && kw == "ref.exn") {
            v.kind = Value::Kind::RefExn;
        } else if (expected && kw == "either") {
            v.kind = Value::Kind::Either;
            while (cur().kind == Kind::LParen)
                v.either.push_back(value(true));
            if (v.either.empty())
                fail("unexpected token");
        } else {
            fail_at(head, "unknown constant " + kw);
        }
        expect_rparen();
        return v;
    }

    Action action()
    {
        Action a;
        expect_lparen();
        std::string kw = atom();
        if (kw == "invoke")
            a.kind = Action::Kind::Invoke;
        else if (kw == "get")
            a.kind = Action::Kind::Get;
        else
            fail_at(at(pos_ - 1), "unknown action " + kw);
        a.module = opt_id();
        a.field = string_tok();
        if (a.kind == Action::Kind::Invoke) {
            while (cur().kind == Kind::LParen)
                a.args.push_back(value(false));
        }
        expect_rparen();
        return a;
    }

    bool at_action() const { return at_group("invoke") || at_group("get"); }

    Command command()
    {
        Command c;
        c.line = cur().line;
        if (cur().kind != Kind::LParen)
            fail("unexpected token");
        if (at(pos_ + 1).kind != Kind::Atom)
            fail_at(at(pos_ + 1), "unexpected token");
        const std::string kw = at(pos_ + 1).text;
        std::size_t close = lx_.match[pos_];

        if (kw == "module") {
            // (module instance $i $m?)
            if (at(pos_ + 2).kind == Kind::Atom && at(pos_ + 2).text == "instance") {
                pos_ += 3;
                c.kind = Command::Kind::ModuleInstance;
                auto first = opt_id();
                auto second = opt_id();
                if (second) {
                    c.name = first;
                    c.second = second;
                } else {
                    c.second = first;
                }
                expect_rparen();
                return c;
            }
            c.kind = Command::Kind::Module;
            c.module = module();
            return c;
        }
        if (kw == "invoke" || kw == "get") {
            c.kind = Command::Kind::Action;
            c.action = action();
            return c;
        }
        pos_ += 2;
        if (kw == "register") {
            c.kind = Command::Kind::Register;
            c.text = string_tok();
            c.name = opt_id();
        } else if (kw == "assert_return") {
            c.kind = Command::Kind::AssertReturn;
            c.action = action();
            while (cur().kind == Kind::LParen)
                c.expected.push_back(value(true));
        } else if (kw == "assert_trap") {
            c.kind = Command::Kind::AssertTrap;
            if (at_group("module")) {
                c.action_is_module = true;
                c.module = module();
            } else {
                c.action = action();
            }
            c.text = string_tok();
        } else if (kw == "assert_exhaustion" || kw == "assert_suspension") {
            c.kind = kw == "assert_exhaustion" ? Command::Kind::AssertExhaustion : Command::Kind::AssertSuspension;
            c.action = action();
            c.text = string_tok();
        } else if (kw == "assert_exception") {
            c.kind = Command::Kind::AssertException;
            c.action = action();
        } else if (kw == "assert_invalid" || kw == "assert_malformed" || kw == "assert_unlinkable" || kw == "assert_uninstantiable") {
            if (kw == "assert_invalid")
                c.kind = Command::Kind::AssertInvalid;
            else if (kw == "assert_malformed")
                c.kind = Command::Kind::AssertMalformed;
            else if (kw == "assert_unlinkable")
                c.kind = Command::Kind::AssertUnlinkable;
            else
                c.kind = Command::Kind::AssertUninstantiable;
            if (!at_group("module"))
                fail("unexpected token");
            if (at(pos_ + 2).kind == Kind::Atom && at(pos_ + 2).text == "instance") {
                c.kind = Command::Kind::Unsupported;
                c.text = kw + " (module instance)";
                pos_ = close + 1;
                return c;
            }
            c.module = module();
            c.text = string_tok();
        } else if (kw == "thread") {
            c.kind = Command::Kind::Thread;
            c.name = opt_id();
            while (at_group("shared")) {
                pos_ += 2;
                while (at_group("module")) {
                    pos_ += 2;
                    auto id = opt_id();
                    if (!id)
                        fail("unexpected token");
                    c.shared.push_back(*id);
                    expect_rparen();
                }
                expect_rparen();
            }
            while (cur().kind == Kind::LParen)
                c.body.push_back(command());
        } else if (kw == "wait") {
            c.kind = Command::Kind::Wait;
            c.name = opt_id();
        } else if (kw == "script" || kw == "input" || kw == "output" || kw == "assert_return_canonical_nan" || kw == "assert_return_arithmetic_nan" || kw == "assert_soft_invalid" || kw == "assert_malformed_custom" || kw == "assert_invalid_custom") {
            c.kind = Command::Kind::Unsupported;
            c.text = kw;
            pos_ = close + 1;
            return c;
        } else {
            fail_at(at(pos_ - 1), "unknown command " + kw);
        }
        expect_rparen();
        return c;
    }

    const Lexed& lx_;
    const std::vector<Token>& t_;
    std::size_t pos_ = 0;
};

void set_error(Error* error, const ParseError& e)
{
    if (error) {
        error->message = e.message;
        error->line = e.line;
        error->column = e.column;
    }
}

} // namespace

std::optional<Script> parse_script(std::string_view source, Error* error)
{
    try {
        Lexed lx = lex(source);
        return ScriptParser(lx).run();
    } catch (const ParseError& e) {
        set_error(error, e);
        return std::nullopt;
    }
}

std::optional<std::vector<std::uint8_t>> parse_module(std::string_view text, Error* error)
{
    try {
        Lexed lx = lex(text);
        const auto& t = lx.tokens;
        std::size_t end = t.size() - 1; // the Eof token
        // `(module $id? field*)` or the fields alone.
        if (t.size() >= 3 && t[0].kind == Kind::LParen && t[1].kind == Kind::Atom && t[1].text == "module") {
            std::size_t close = lx.match[0];
            if (close + 1 != end)
                throw ParseError{ "unexpected token", t[close + 1].line, t[close + 1].column };
            std::size_t begin = 2;
            if (t[begin].kind == Kind::Id)
                ++begin;
            return encode_module(lx, begin, close);
        }
        return encode_module(lx, 0, end);
    } catch (const ParseError& e) {
        set_error(error, e);
        return std::nullopt;
    }
}

} // namespace sashfold::wast
