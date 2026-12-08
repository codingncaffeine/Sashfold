// Text-format modules (text/modules.rst, text/types.rst,
// text/instructions.rst) parsed and encoded to the binary format
// (binary/*.rst) in one pass over the fields, after a scan that binds every
// identifier (identifiers scope over the whole module, text before them
// included) and a pass that reads the type definitions (a function's
// parameters come from its type, which may be written later).

#include "WastInternal.h"
#include "WastOps.h"

#include <bit>
#include <cstring>
#include <unordered_map>

namespace sashfold::wast::detail {

namespace {

using Buf = std::vector<std::uint8_t>;
using Kind = Token::Kind;

void put_u(Buf& b, std::uint64_t v)
{
    do {
        std::uint8_t byte = v & 0x7f;
        v >>= 7;
        if (v)
            byte |= 0x80;
        b.push_back(byte);
    } while (v);
}

void put_s(Buf& b, std::int64_t v)
{
    for (;;) {
        std::uint8_t byte = v & 0x7f;
        v >>= 7; // arithmetic shift
        bool done = (v == 0 && !(byte & 0x40)) || (v == -1 && (byte & 0x40));
        if (!done)
            byte |= 0x80;
        b.push_back(byte);
        if (done)
            return;
    }
}

void put_bytes(Buf& b, const Buf& more)
{
    b.insert(b.end(), more.begin(), more.end());
}

void put_name(Buf& b, std::string_view s)
{
    put_u(b, s.size());
    b.insert(b.end(), s.begin(), s.end());
}

void put_section(Buf& out, std::uint8_t id, std::uint32_t count, const Buf& body)
{
    Buf content;
    put_u(content, count);
    put_bytes(content, body);
    out.push_back(id);
    put_u(out, content.size());
    put_bytes(out, content);
}

// Heap type and reference type shorthands (binary/types.rst).
std::optional<std::uint8_t> abstract_heap(std::string_view s)
{
    static const std::unordered_map<std::string_view, std::uint8_t> m = {
        { "func", 0x70 },
        { "extern", 0x6F },
        { "any", 0x6E },
        { "eq", 0x6D },
        { "i31", 0x6C },
        { "struct", 0x6B },
        { "array", 0x6A },
        { "exn", 0x69 },
        { "none", 0x71 },
        { "nofunc", 0x73 },
        { "noextern", 0x72 },
        { "noexn", 0x74 },
    };
    auto it = m.find(s);
    if (it == m.end())
        return std::nullopt;
    return it->second;
}

std::optional<std::uint8_t> ref_shorthand(std::string_view s)
{
    static const std::unordered_map<std::string_view, std::uint8_t> m = {
        { "funcref", 0x70 },
        { "externref", 0x6F },
        { "anyref", 0x6E },
        { "eqref", 0x6D },
        { "i31ref", 0x6C },
        { "structref", 0x6B },
        { "arrayref", 0x6A },
        { "exnref", 0x69 },
        { "nullref", 0x71 },
        { "nullfuncref", 0x73 },
        { "nullexternref", 0x72 },
        { "nullexnref", 0x74 },
    };
    auto it = m.find(s);
    if (it == m.end())
        return std::nullopt;
    return it->second;
}

std::optional<std::uint8_t> num_type(std::string_view s)
{
    if (s == "i32")
        return 0x7F;
    if (s == "i64")
        return 0x7E;
    if (s == "f32")
        return 0x7D;
    if (s == "f64")
        return 0x7C;
    if (s == "v128")
        return 0x7B;
    return std::nullopt;
}

struct Space {
    const char* kind;
    std::unordered_map<std::string, std::uint32_t> names;
    std::uint32_t count = 0;
};

// What the encoder knows about each type index.
struct TypeEntry {
    bool is_func = false;
    bool implicit_match = false; // a singular final function type with no supertypes
    std::vector<Buf> params;
    std::vector<Buf> results;
    std::unordered_map<std::string, std::uint32_t> field_names;
};

struct Signature {
    std::uint32_t type_index = 0;
    std::vector<std::optional<std::string>> param_names; // one per parameter
    std::vector<Buf> param_types;
};

struct Elem {
    // Mode: 0 active, 1 passive, 2 declarative.
    int mode = 1;
    std::uint32_t table = 0;
    Buf offset;                // active: the offset expression with its end
    bool func_indices = false; // written as function indices: elemkind 0x00, type (ref func)
    std::vector<std::uint32_t> funcs;
    Buf reftype;            // otherwise: the element type
    std::vector<Buf> exprs; // ...and the expressions, each with its end
};

class Encoder {
public:
    Encoder(const Lexed& lx, std::size_t begin, std::size_t end)
        : lx_(lx)
        , t_(lx.tokens)
        , begin_(begin)
        , end_(end)
    {
    }

    Buf run()
    {
        scan();
        read_types();
        pos_ = begin_;
        while (pos_ < end_)
            field();
        return assemble();
    }

private:
    // ---- tokens ------------------------------------------------------

    [[noreturn]] void fail_at(const Token& t, std::string msg) const
    {
        throw ParseError{ std::move(msg), t.line, t.column };
    }
    [[noreturn]] void fail(std::string msg) const { fail_at(cur(), std::move(msg)); }

    const Token& cur() const { return t_[pos_]; }
    const Token& at(std::size_t k) const { return t_[std::min(k, t_.size() - 1)]; }

    bool is_atom(std::string_view s) const { return cur().kind == Kind::Atom && cur().text == s; }
    bool is_lparen() const { return cur().kind == Kind::LParen; }
    bool is_rparen() const { return cur().kind == Kind::RParen; }
    // `( kw`
    bool at_group(std::string_view kw) const
    {
        return is_lparen() && at(pos_ + 1).kind == Kind::Atom && at(pos_ + 1).text == kw;
    }
    bool group_at(std::size_t p, std::string_view kw) const
    {
        return at(p).kind == Kind::LParen && at(p + 1).kind == Kind::Atom && at(p + 1).text == kw;
    }

    void expect_lparen()
    {
        if (!is_lparen())
            fail("unexpected token");
        ++pos_;
    }
    void expect_rparen()
    {
        if (!is_rparen())
            fail(cur().kind == Kind::Atom ? "unexpected token" : "unexpected token");
        ++pos_;
    }
    void expect_atom(std::string_view s)
    {
        if (!is_atom(s))
            fail("unexpected token");
        ++pos_;
    }
    void open(std::string_view kw)
    {
        expect_lparen();
        expect_atom(kw);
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

    std::string name_tok()
    {
        const Token& tok = cur();
        std::string s = string_tok();
        if (!valid_utf8(s))
            fail_at(tok, "malformed UTF-8 encoding");
        return s;
    }

    bool is_nat_atom(const Token& tok) const
    {
        return tok.kind == Kind::Atom && !tok.text.empty() && tok.text[0] >= '0' && tok.text[0] <= '9';
    }
    bool at_var() const { return cur().kind == Kind::Id || is_nat_atom(cur()); }

    std::uint64_t nat(std::uint64_t max)
    {
        if (cur().kind != Kind::Atom)
            fail("unexpected token");
        auto v = parse_nat(cur().text, max);
        if (!v) {
            if (is_nat_atom(cur()) && parse_nat(cur().text, UINT64_MAX))
                fail("constant out of range");
            fail("unexpected token");
        }
        ++pos_;
        return *v;
    }
    std::uint32_t u32() { return static_cast<std::uint32_t>(nat(UINT32_MAX)); }

    // ---- identifiers ---------------------------------------------------

    void bind(Space& sp, const std::optional<std::string>& id, const Token& where)
    {
        if (id) {
            if (sp.names.count(*id))
                fail_at(where, std::string("duplicate ") + sp.kind + " $" + *id);
            sp.names.emplace(*id, sp.count);
        }
        ++sp.count;
    }

    std::uint32_t var(const Space& sp)
    {
        const Token& tok = cur();
        if (tok.kind == Kind::Id) {
            auto it = sp.names.find(tok.text);
            if (it == sp.names.end())
                fail(std::string("unknown ") + sp.kind + " $" + tok.text);
            ++pos_;
            return it->second;
        }
        if (is_nat_atom(tok))
            return u32();
        fail("unexpected token");
    }

    // ---- pass 1: bind module-level identifiers ------------------------

    Space* space_for(std::string_view kind)
    {
        if (kind == "func")
            return &funcs_;
        if (kind == "table")
            return &tables_;
        if (kind == "memory")
            return &mems_;
        if (kind == "global")
            return &globals_;
        if (kind == "tag")
            return &tags_;
        return nullptr;
    }

    void scan()
    {
        std::size_t p = begin_;
        const char* first_def = nullptr;
        while (p < end_) {
            pos_ = p;
            if (!is_lparen())
                fail("unexpected token");
            std::size_t close = lx_.match[p];
            if (at(p + 1).kind != Kind::Atom)
                fail_at(at(p + 1), "unexpected token");
            const std::string& kw = at(p + 1).text;
            std::size_t q = p + 2;
            auto id_at = [&](std::size_t k) -> std::optional<std::string> {
                if (at(k).kind == Kind::Id)
                    return at(k).text;
                return std::nullopt;
            };
            if (kw == "type") {
                bind(types_, id_at(q), at(q));
            } else if (kw == "rec") {
                while (q < close) {
                    if (!group_at(q, "type"))
                        fail_at(at(q), "unexpected token");
                    bind(types_, id_at(q + 2), at(q + 2));
                    q = lx_.match[q] + 1;
                }
            } else if (kw == "import") {
                if (first_def)
                    fail_at(at(p), std::string("import after ") + first_def);
                // (import "m" "n" (kind $id? ...))
                q += 2;
                if (at(q).kind != Kind::LParen || at(q + 1).kind != Kind::Atom)
                    fail_at(at(q), "unexpected token");
                Space* sp = space_for(at(q + 1).text);
                if (!sp)
                    fail_at(at(q + 1), "unexpected token");
                bind(*sp, id_at(q + 2), at(q + 2));
            } else if (Space* sp = space_for(kw)) {
                auto id = id_at(q);
                if (id)
                    ++q;
                while (group_at(q, "export"))
                    q = lx_.match[q] + 1;
                if (group_at(q, "import")) {
                    if (first_def)
                        fail_at(at(p), std::string("import after ") + first_def);
                } else {
                    if (!first_def)
                        first_def = sp->kind;
                    // An inline element or data segment defines one more segment.
                    for (std::size_t k = q; k < close; ++k) {
                        if (at(k).kind == Kind::LParen) {
                            if (kw == "table" && group_at(k, "elem"))
                                ++elems_.count;
                            if (kw == "memory" && group_at(k, "data"))
                                ++datas_.count;
                            k = lx_.match[k];
                        }
                    }
                }
                bind(*sp, id, at(p + 2));
            } else if (kw == "elem") {
                bind(elems_, id_at(q), at(q));
            } else if (kw == "data") {
                bind(datas_, id_at(q), at(q));
            } else if (kw == "export" || kw == "start") {
            } else {
                fail_at(at(p + 1), "unknown module field");
            }
            p = close + 1;
        }
    }

    // ---- types ---------------------------------------------------------

    bool at_reftype() const
    {
        if (cur().kind == Kind::Atom && ref_shorthand(cur().text))
            return true;
        return at_group("ref");
    }
    bool at_valtype() const
    {
        if (cur().kind == Kind::Atom && (num_type(cur().text) || ref_shorthand(cur().text)))
            return true;
        return at_group("ref");
    }

    void heaptype(Buf& out)
    {
        if (cur().kind == Kind::Atom) {
            if (auto h = abstract_heap(cur().text)) {
                ++pos_;
                out.push_back(*h);
                return;
            }
        }
        if (!at_var())
            fail("unexpected token");
        put_s(out, var(types_));
    }

    // Returns true when the reference type is nullable.
    bool reftype(Buf& out)
    {
        if (cur().kind == Kind::Atom) {
            if (auto r = ref_shorthand(cur().text)) {
                ++pos_;
                out.push_back(*r);
                return true;
            }
        }
        open("ref");
        bool nullable = false;
        if (is_atom("null")) {
            nullable = true;
            ++pos_;
        }
        Buf ht;
        heaptype(ht);
        expect_rparen();
        if (nullable && ht.size() == 1 && ht[0] >= 0x69 && ht[0] <= 0x74) {
            out.push_back(ht[0]); // the one-byte shorthand
        } else {
            out.push_back(nullable ? 0x63 : 0x64);
            put_bytes(out, ht);
        }
        return nullable;
    }

    Buf valtype()
    {
        Buf out;
        if (cur().kind == Kind::Atom) {
            if (auto n = num_type(cur().text)) {
                ++pos_;
                out.push_back(*n);
                return out;
            }
        }
        if (!at_reftype())
            fail("unexpected token");
        reftype(out);
        return out;
    }

    Buf storagetype()
    {
        if (is_atom("i8")) {
            ++pos_;
            return Buf{ 0x78 };
        }
        if (is_atom("i16")) {
            ++pos_;
            return Buf{ 0x77 };
        }
        return valtype();
    }

    void fieldtype(Buf& out)
    {
        if (at_group("mut")) {
            pos_ += 2;
            put_bytes(out, storagetype());
            out.push_back(1);
            expect_rparen();
        } else {
            put_bytes(out, storagetype());
            out.push_back(0);
        }
    }

    // (param ...)* (result ...)*: parameter names are returned when allowed.
    void params_results(std::vector<Buf>& params, std::vector<std::optional<std::string>>* names, std::vector<Buf>& results, bool& any_clause, bool allow_names)
    {
        while (at_group("param")) {
            any_clause = true;
            pos_ += 2;
            if (cur().kind == Kind::Id) {
                if (!allow_names)
                    fail("unexpected token");
                std::string id = t_[pos_++].text;
                params.push_back(valtype());
                if (names)
                    names->push_back(id);
                expect_rparen();
                continue;
            }
            while (!is_rparen()) {
                params.push_back(valtype());
                if (names)
                    names->push_back(std::nullopt);
            }
            ++pos_;
        }
        while (at_group("result")) {
            any_clause = true;
            pos_ += 2;
            while (!is_rparen())
                results.push_back(valtype());
            ++pos_;
        }
    }

    void comptype(Buf& out, TypeEntry& te)
    {
        expect_lparen();
        if (is_atom("func")) {
            ++pos_;
            bool any = false;
            params_results(te.params, nullptr, te.results, any, true);
            expect_rparen();
            te.is_func = true;
            out.push_back(0x60);
            put_u(out, te.params.size());
            for (auto& p : te.params)
                put_bytes(out, p);
            put_u(out, te.results.size());
            for (auto& r : te.results)
                put_bytes(out, r);
        } else if (is_atom("struct")) {
            ++pos_;
            Buf fields;
            std::uint32_t n = 0;
            while (at_group("field")) {
                pos_ += 2;
                if (cur().kind == Kind::Id) {
                    const Token& where = cur();
                    std::string id = t_[pos_++].text;
                    if (te.field_names.count(id))
                        fail_at(where, "duplicate field $" + id);
                    te.field_names.emplace(id, n);
                    fieldtype(fields);
                    ++n;
                    expect_rparen();
                    continue;
                }
                while (!is_rparen()) {
                    fieldtype(fields);
                    ++n;
                }
                ++pos_;
            }
            expect_rparen();
            out.push_back(0x5F);
            put_u(out, n);
            put_bytes(out, fields);
        } else if (is_atom("array")) {
            ++pos_;
            out.push_back(0x5E);
            fieldtype(out);
            expect_rparen();
        } else {
            fail("unexpected token");
        }
    }

    // `(type $id? subtype)` at pos_.
    void typedef_(Buf& out, TypeEntry& te, bool singular)
    {
        open("type");
        opt_id();
        if (at_group("sub")) {
            pos_ += 2;
            bool final_ = false;
            if (is_atom("final")) {
                final_ = true;
                ++pos_;
            }
            std::vector<std::uint32_t> supers;
            while (at_var())
                supers.push_back(var(types_));
            Buf ct;
            comptype(ct, te);
            expect_rparen();
            if (final_ && supers.empty()) {
                put_bytes(out, ct);
                te.implicit_match = singular && te.is_func;
            } else {
                out.push_back(final_ ? 0x4F : 0x50);
                put_u(out, supers.size());
                for (auto s : supers)
                    put_u(out, s);
                put_bytes(out, ct);
            }
        } else {
            comptype(out, te);
            te.implicit_match = singular && te.is_func;
        }
        expect_rparen();
    }

    void read_types()
    {
        std::size_t p = begin_;
        while (p < end_) {
            std::size_t close = lx_.match[p];
            pos_ = p;
            if (group_at(p, "type")) {
                TypeEntry te;
                Buf b;
                typedef_(b, te, true);
                type_entries_.push_back(std::move(te));
                put_bytes(type_sec_, b);
                ++type_groups_;
            } else if (group_at(p, "rec")) {
                pos_ += 2;
                Buf members;
                std::uint32_t n = 0;
                std::size_t count = 0;
                for (std::size_t q = pos_; q < close; q = lx_.match[q] + 1)
                    ++count;
                while (!is_rparen()) {
                    TypeEntry te;
                    typedef_(members, te, count == 1);
                    type_entries_.push_back(std::move(te));
                    ++n;
                }
                type_sec_.push_back(0x4E);
                put_u(type_sec_, n);
                put_bytes(type_sec_, members);
                ++type_groups_;
            }
            p = close + 1;
        }
    }

    // The smallest type index of a singular final function type with these
    // parameters and results, appending one when there is none
    // (text/types.rst, type use abbreviations).
    std::uint32_t implicit_type(const std::vector<Buf>& params, const std::vector<Buf>& results)
    {
        for (std::size_t i = 0; i < type_entries_.size(); ++i) {
            const TypeEntry& te = type_entries_[i];
            if (te.implicit_match && te.params == params && te.results == results)
                return static_cast<std::uint32_t>(i);
        }
        TypeEntry te;
        te.is_func = true;
        te.implicit_match = true;
        te.params = params;
        te.results = results;
        type_sec_.push_back(0x60);
        put_u(type_sec_, params.size());
        for (auto& p : params)
            put_bytes(type_sec_, p);
        put_u(type_sec_, results.size());
        for (auto& r : results)
            put_bytes(type_sec_, r);
        ++type_groups_;
        type_entries_.push_back(std::move(te));
        return static_cast<std::uint32_t>(type_entries_.size() - 1);
    }

    Signature typeuse(bool allow_names)
    {
        Signature sig;
        std::optional<std::uint32_t> explicit_index;
        const Token& where = cur();
        if (at_group("type")) {
            pos_ += 2;
            explicit_index = var(types_);
            expect_rparen();
        }
        std::vector<Buf> params, results;
        std::vector<std::optional<std::string>> names;
        bool any = false;
        params_results(params, &names, results, any, allow_names);
        if (explicit_index) {
            sig.type_index = *explicit_index;
            const TypeEntry* te = *explicit_index < type_entries_.size() ? &type_entries_[*explicit_index] : nullptr;
            if (any) {
                if (!te || !te->is_func || te->params != params || te->results != results)
                    fail_at(where, "inline function type");
                sig.param_names = std::move(names);
                sig.param_types = std::move(params);
            } else if (te && te->is_func) {
                sig.param_names.assign(te->params.size(), std::nullopt);
                sig.param_types = te->params;
            }
            return sig;
        }
        sig.type_index = implicit_type(params, results);
        sig.param_names = std::move(names);
        sig.param_types = std::move(params);
        return sig;
    }

    // A block type: a type use, where no type use or a single result is
    // the value type shorthand (text/instructions.rst).
    Buf blocktype()
    {
        Buf out;
        const Token& where = cur();
        if (at_group("type")) {
            pos_ += 2;
            std::uint32_t x = var(types_);
            expect_rparen();
            std::vector<Buf> params, results;
            bool any = false;
            params_results(params, nullptr, results, any, false);
            if (any) {
                const TypeEntry* te = x < type_entries_.size() ? &type_entries_[x] : nullptr;
                if (!te || !te->is_func || te->params != params || te->results != results)
                    fail_at(where, "inline function type");
            }
            put_s(out, x);
            return out;
        }
        std::vector<Buf> params, results;
        bool any = false;
        params_results(params, nullptr, results, any, false);
        if (params.empty() && results.size() <= 1) {
            if (results.empty())
                out.push_back(0x40);
            else
                put_bytes(out, results[0]);
            return out;
        }
        put_s(out, implicit_type(params, results));
        return out;
    }

    // ---- instructions -------------------------------------------------

    struct FuncCtx {
        std::unordered_map<std::string, std::uint32_t> locals;
        std::uint32_t nlocals = 0;
        std::vector<std::optional<std::string>> labels;
    };

    std::uint32_t label()
    {
        const Token& tok = cur();
        if (tok.kind == Kind::Id) {
            auto& ls = fn_->labels;
            for (std::size_t i = ls.size(); i-- > 0;) {
                if (ls[i] && *ls[i] == tok.text) {
                    ++pos_;
                    return static_cast<std::uint32_t>(ls.size() - 1 - i);
                }
            }
            fail("unknown label $" + tok.text);
        }
        if (is_nat_atom(tok))
            return u32();
        fail("unexpected token");
    }

    std::uint32_t local()
    {
        const Token& tok = cur();
        if (tok.kind == Kind::Id) {
            auto it = fn_->locals.find(tok.text);
            if (it == fn_->locals.end())
                fail("unknown local $" + tok.text);
            ++pos_;
            return it->second;
        }
        if (is_nat_atom(tok))
            return u32();
        fail("unexpected token");
    }

    void end_label(const std::optional<std::string>& lbl)
    {
        if (cur().kind == Kind::Id) {
            if (!lbl || *lbl != cur().text)
                fail("mismatching label");
            ++pos_;
        }
    }

    static void put_op(Buf& out, const OpInfo& op, std::uint32_t code)
    {
        if (op.prefix) {
            out.push_back(op.prefix);
            put_u(out, code);
        } else {
            out.push_back(static_cast<std::uint8_t>(code));
        }
    }

    void memarg(Buf& out, std::uint8_t natural, std::uint32_t mem)
    {
        std::uint64_t offset = 0;
        std::uint64_t align_log2 = natural;
        if (cur().kind == Kind::Atom && cur().text.starts_with("offset=")) {
            auto v = parse_nat(std::string_view(cur().text).substr(7), UINT64_MAX);
            if (!v)
                fail("unknown operator");
            offset = *v;
            ++pos_;
        }
        if (cur().kind == Kind::Atom && cur().text.starts_with("align=")) {
            auto v = parse_nat(std::string_view(cur().text).substr(6), UINT64_MAX);
            if (!v)
                fail("unknown operator");
            if (*v == 0 || (*v & (*v - 1)) != 0)
                fail("alignment");
            align_log2 = static_cast<std::uint64_t>(std::countr_zero(*v));
            ++pos_;
        }
        if (mem != 0) {
            put_u(out, align_log2 | 0x40);
            put_u(out, mem);
        } else {
            put_u(out, align_log2);
        }
        put_u(out, offset);
    }

    std::uint8_t lane_index()
    {
        if (!is_nat_atom(cur()))
            fail("unexpected token");
        auto v = parse_nat(cur().text, 255);
        if (!v)
            fail("malformed lane index");
        ++pos_;
        return static_cast<std::uint8_t>(*v);
    }

    void v128_const(Buf& out)
    {
        if (cur().kind != Kind::Atom)
            fail("unexpected token");
        std::string shape = cur().text;
        ++pos_;
        auto need = [&]() -> const std::string& {
            if (cur().kind != Kind::Atom)
                fail("wrong number of lane literals");
            return cur().text;
        };
        auto put_le = [&](std::uint64_t v, int bytes) {
            for (int i = 0; i < bytes; ++i)
                out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
        };
        int lanes, bytes;
        bool is_float = false;
        if (shape == "i8x16") {
            lanes = 16, bytes = 1;
        } else if (shape == "i16x8") {
            lanes = 8, bytes = 2;
        } else if (shape == "i32x4") {
            lanes = 4, bytes = 4;
        } else if (shape == "i64x2") {
            lanes = 2, bytes = 8;
        } else if (shape == "f32x4") {
            lanes = 4, bytes = 4, is_float = true;
        } else if (shape == "f64x2") {
            lanes = 2, bytes = 8, is_float = true;
        } else {
            --pos_;
            fail("unexpected token");
        }
        for (int i = 0; i < lanes; ++i) {
            const std::string& s = need();
            std::optional<std::uint64_t> v;
            if (is_float) {
                if (bytes == 4) {
                    auto f = parse_f32(s);
                    if (f)
                        v = *f;
                } else {
                    v = parse_f64(s);
                }
            } else {
                v = parse_int(s, bytes * 8);
            }
            if (!v)
                fail("constant out of range");
            put_le(*v, bytes);
            ++pos_;
        }
    }

    void instr_imm(const OpInfo& op, Buf& out)
    {
        switch (op.imm) {
        case Imm::None:
            put_op(out, op, op.code);
            return;
        case Imm::Block:
            fail("unexpected token"); // handled by the callers
        case Imm::MemArg: {
            put_op(out, op, op.code);
            std::uint32_t mem = at_var() ? var(mems_) : 0;
            memarg(out, op.align, mem);
            return;
        }
        case Imm::MemArgLane: {
            put_op(out, op, op.code);
            std::uint32_t mem = 0;
            if (cur().kind == Kind::Id) {
                mem = var(mems_);
            } else if (is_nat_atom(cur())) {
                const Token& next = at(pos_ + 1);
                bool memarg_next = next.kind == Kind::Atom && (next.text.starts_with("offset=") || next.text.starts_with("align="));
                if (memarg_next || is_nat_atom(next))
                    mem = var(mems_);
            }
            memarg(out, op.align, mem);
            out.push_back(lane_index());
            return;
        }
        case Imm::Lane:
            put_op(out, op, op.code);
            out.push_back(lane_index());
            return;
        case Imm::Shuffle:
            put_op(out, op, op.code);
            for (int i = 0; i < 16; ++i) {
                if (!is_nat_atom(cur()))
                    fail("invalid lane length");
                out.push_back(lane_index());
            }
            return;
        case Imm::I32: {
            put_op(out, op, op.code);
            if (cur().kind != Kind::Atom)
                fail("unexpected token");
            auto v = parse_int(cur().text, 32);
            if (!v)
                fail("constant out of range");
            ++pos_;
            put_s(out, static_cast<std::int32_t>(static_cast<std::uint32_t>(*v)));
            return;
        }
        case Imm::I64: {
            put_op(out, op, op.code);
            if (cur().kind != Kind::Atom)
                fail("unexpected token");
            auto v = parse_int(cur().text, 64);
            if (!v)
                fail("constant out of range");
            ++pos_;
            put_s(out, static_cast<std::int64_t>(*v));
            return;
        }
        case Imm::F32: {
            put_op(out, op, op.code);
            if (cur().kind != Kind::Atom)
                fail("unexpected token");
            auto v = parse_f32(cur().text);
            if (!v)
                fail("constant out of range");
            ++pos_;
            for (int i = 0; i < 4; ++i)
                out.push_back(static_cast<std::uint8_t>(*v >> (8 * i)));
            return;
        }
        case Imm::F64: {
            put_op(out, op, op.code);
            if (cur().kind != Kind::Atom)
                fail("unexpected token");
            auto v = parse_f64(cur().text);
            if (!v)
                fail("constant out of range");
            ++pos_;
            for (int i = 0; i < 8; ++i)
                out.push_back(static_cast<std::uint8_t>(*v >> (8 * i)));
            return;
        }
        case Imm::V128:
            put_op(out, op, op.code);
            v128_const(out);
            return;
        case Imm::Label:
            put_op(out, op, op.code);
            put_u(out, label());
            return;
        case Imm::BrTable: {
            put_op(out, op, op.code);
            std::vector<std::uint32_t> ls;
            while (at_var())
                ls.push_back(label());
            if (ls.empty())
                fail("unexpected token");
            put_u(out, ls.size() - 1);
            for (auto l : ls)
                put_u(out, l);
            return;
        }
        case Imm::Func:
            put_op(out, op, op.code);
            put_u(out, var(funcs_));
            return;
        case Imm::CallIndirect: {
            put_op(out, op, op.code);
            std::uint32_t table = at_var() ? var(tables_) : 0;
            Signature sig = typeuse(false);
            put_u(out, sig.type_index);
            put_u(out, table);
            return;
        }
        case Imm::Type:
            put_op(out, op, op.code);
            put_u(out, var(types_));
            return;
        case Imm::TypeField: {
            put_op(out, op, op.code);
            std::uint32_t x = var(types_);
            put_u(out, x);
            if (cur().kind == Kind::Id) {
                const Token& tok = cur();
                if (x >= type_entries_.size() || !type_entries_[x].field_names.count(tok.text))
                    fail("unknown field $" + tok.text);
                put_u(out, type_entries_[x].field_names.at(tok.text));
                ++pos_;
            } else {
                put_u(out, u32());
            }
            return;
        }
        case Imm::TypeType:
            put_op(out, op, op.code);
            put_u(out, var(types_));
            put_u(out, var(types_));
            return;
        case Imm::TypeData:
            put_op(out, op, op.code);
            put_u(out, var(types_));
            put_u(out, var(datas_));
            uses_data_count_ = true;
            return;
        case Imm::TypeElem:
            put_op(out, op, op.code);
            put_u(out, var(types_));
            put_u(out, var(elems_));
            return;
        case Imm::ArrayNewFixed:
            put_op(out, op, op.code);
            put_u(out, var(types_));
            put_u(out, u32());
            return;
        case Imm::Local:
            put_op(out, op, op.code);
            put_u(out, local());
            return;
        case Imm::Global:
            put_op(out, op, op.code);
            put_u(out, var(globals_));
            return;
        case Imm::Table:
            put_op(out, op, op.code);
            put_u(out, at_var() ? var(tables_) : 0);
            return;
        case Imm::TableTable: {
            put_op(out, op, op.code);
            std::uint32_t a = 0, b = 0;
            if (at_var()) {
                a = var(tables_);
                b = var(tables_);
            }
            put_u(out, a);
            put_u(out, b);
            return;
        }
        case Imm::TableInit: {
            put_op(out, op, op.code);
            std::uint32_t table = 0, elem;
            std::size_t save = pos_;
            // Two indices: table then element segment; one: the segment.
            if (at_var()) {
                ++pos_;
                bool two = at_var();
                pos_ = save;
                if (two)
                    table = var(tables_);
            }
            elem = var(elems_);
            put_u(out, elem);
            put_u(out, table);
            return;
        }
        case Imm::Elem:
            put_op(out, op, op.code);
            put_u(out, var(elems_));
            return;
        case Imm::Data:
            put_op(out, op, op.code);
            put_u(out, var(datas_));
            uses_data_count_ = true;
            return;
        case Imm::Mem:
            put_op(out, op, op.code);
            put_u(out, at_var() ? var(mems_) : 0);
            return;
        case Imm::MemMem: {
            put_op(out, op, op.code);
            std::uint32_t a = 0, b = 0;
            if (at_var()) {
                a = var(mems_);
                b = var(mems_);
            }
            put_u(out, a);
            put_u(out, b);
            return;
        }
        case Imm::MemInit: {
            put_op(out, op, op.code);
            std::uint32_t mem = 0;
            std::size_t save = pos_;
            if (at_var()) {
                ++pos_;
                bool two = at_var();
                pos_ = save;
                if (two)
                    mem = var(mems_);
            }
            put_u(out, var(datas_));
            put_u(out, mem);
            uses_data_count_ = true;
            return;
        }
        case Imm::Select: {
            if (!at_group("result")) {
                put_op(out, op, op.code);
                return;
            }
            std::vector<Buf> types;
            while (at_group("result")) {
                pos_ += 2;
                while (!is_rparen())
                    types.push_back(valtype());
                ++pos_;
            }
            out.push_back(0x1C);
            put_u(out, types.size());
            for (auto& t : types)
                put_bytes(out, t);
            return;
        }
        case Imm::RefNull:
            put_op(out, op, op.code);
            heaptype(out);
            return;
        case Imm::RefTest: {
            Buf rt;
            bool nullable = reftype(rt);
            put_op(out, op, op.code + (nullable ? 1 : 0));
            // The instruction takes a heap type; the shorthand byte is one.
            if (rt[0] == 0x63 || rt[0] == 0x64)
                out.insert(out.end(), rt.begin() + 1, rt.end());
            else
                put_bytes(out, rt);
            return;
        }
        case Imm::BrOnCast: {
            put_op(out, op, op.code);
            std::uint32_t l = label();
            Buf rt1, rt2;
            bool n1 = reftype(rt1);
            bool n2 = reftype(rt2);
            out.push_back(static_cast<std::uint8_t>((n1 ? 1 : 0) | (n2 ? 2 : 0)));
            put_u(out, l);
            auto heap_of = [&](const Buf& rt) {
                if (rt[0] == 0x63 || rt[0] == 0x64)
                    out.insert(out.end(), rt.begin() + 1, rt.end());
                else
                    put_bytes(out, rt);
            };
            heap_of(rt1);
            heap_of(rt2);
            return;
        }
        case Imm::Tag:
            put_op(out, op, op.code);
            put_u(out, var(tags_));
            return;
        case Imm::Fence:
            put_op(out, op, op.code);
            out.push_back(0x00);
            return;
        }
    }

    // Catch clauses of try_table, resolved outside the block's own label.
    void catches(Buf& out)
    {
        Buf clauses;
        std::uint32_t n = 0;
        for (;;) {
            if (at_group("catch")) {
                pos_ += 2;
                clauses.push_back(0x00);
                put_u(clauses, var(tags_));
                put_u(clauses, label());
            } else if (at_group("catch_ref")) {
                pos_ += 2;
                clauses.push_back(0x01);
                put_u(clauses, var(tags_));
                put_u(clauses, label());
            } else if (at_group("catch_all")) {
                pos_ += 2;
                clauses.push_back(0x02);
                put_u(clauses, label());
            } else if (at_group("catch_all_ref")) {
                pos_ += 2;
                clauses.push_back(0x03);
                put_u(clauses, label());
            } else {
                break;
            }
            expect_rparen();
            ++n;
        }
        put_u(out, n);
        put_bytes(out, clauses);
    }

    bool at_block_end() const
    {
        if (cur().kind != Kind::Atom)
            return false;
        const std::string& s = cur().text;
        return s == "end" || s == "else" || s == "catch" || s == "catch_all" || s == "delegate";
    }

    void instrs(Buf& out)
    {
        for (;;) {
            const Token& tok = cur();
            if (tok.kind == Kind::RParen || tok.kind == Kind::Eof)
                return;
            if (tok.kind == Kind::LParen) {
                folded(out);
                continue;
            }
            if (tok.kind == Kind::Atom) {
                if (at_block_end())
                    return;
                plain(out);
                continue;
            }
            fail("unexpected token");
        }
    }

    const OpInfo& lookup(const Token& tok)
    {
        const OpInfo* op = tok.kind == Kind::Atom ? find_op(tok.text) : nullptr;
        if (!op)
            fail_at(tok, "unknown operator");
        return *op;
    }

    void plain(Buf& out)
    {
        const Token& tok = cur();
        const OpInfo& op = lookup(tok);
        ++pos_;
        if (op.imm != Imm::Block) {
            instr_imm(op, out);
            return;
        }
        auto lbl = opt_id();
        Buf bt = blocktype();
        if (tok.text == "try") {
            legacy_try_plain(out, bt, lbl);
            return;
        }
        out.push_back(static_cast<std::uint8_t>(op.code));
        if (tok.text == "try_table") {
            put_bytes(out, bt);
            catches(out);
        } else {
            put_bytes(out, bt);
        }
        fn_->labels.push_back(lbl);
        instrs(out);
        if (tok.text == "if" && is_atom("else")) {
            ++pos_;
            end_label(lbl);
            out.push_back(0x05);
            instrs(out);
        }
        if (!is_atom("end"))
            fail("unexpected token");
        ++pos_;
        end_label(lbl);
        fn_->labels.pop_back();
        out.push_back(0x0B);
    }

    // Legacy `try bt instr* (catch x instr*)* (catch_all instr*)? end` or
    // `try bt instr* delegate l`; the delegate label is resolved outside
    // the try block.
    void legacy_try_plain(Buf& out, const Buf& bt, const std::optional<std::string>& lbl)
    {
        out.push_back(0x06);
        put_bytes(out, bt);
        fn_->labels.push_back(lbl);
        instrs(out);
        bool any_catch = false, catch_all = false;
        for (;;) {
            if (is_atom("catch") && !catch_all) {
                ++pos_;
                any_catch = true;
                out.push_back(0x07);
                put_u(out, var(tags_));
                instrs(out);
            } else if (is_atom("catch_all") && !catch_all) {
                ++pos_;
                any_catch = catch_all = true;
                out.push_back(0x19);
                instrs(out);
            } else if (is_atom("delegate") && !any_catch) {
                ++pos_;
                fn_->labels.pop_back();
                out.push_back(0x18);
                put_u(out, label());
                return;
            } else {
                break;
            }
        }
        if (!is_atom("end"))
            fail("unexpected token");
        ++pos_;
        end_label(lbl);
        fn_->labels.pop_back();
        out.push_back(0x0B);
    }

    // `(try bt (do instr*) (catch x instr*)* (catch_all instr*)?)` or
    // `(try bt (do instr*) (delegate l))`, after the block type.
    void legacy_try_folded(Buf& out, const Buf& bt, const std::optional<std::string>& lbl)
    {
        out.push_back(0x06);
        put_bytes(out, bt);
        fn_->labels.push_back(lbl);
        open("do");
        instrs(out);
        expect_rparen();
        bool any_catch = false, catch_all = false;
        for (;;) {
            if (at_group("catch") && !catch_all) {
                pos_ += 2;
                any_catch = true;
                out.push_back(0x07);
                put_u(out, var(tags_));
                instrs(out);
                expect_rparen();
            } else if (at_group("catch_all") && !catch_all) {
                pos_ += 2;
                any_catch = catch_all = true;
                out.push_back(0x19);
                instrs(out);
                expect_rparen();
            } else if (at_group("delegate") && !any_catch) {
                pos_ += 2;
                fn_->labels.pop_back();
                out.push_back(0x18);
                put_u(out, label());
                expect_rparen();
                expect_rparen();
                return;
            } else {
                break;
            }
        }
        fn_->labels.pop_back();
        expect_rparen();
        out.push_back(0x0B);
    }

    void folded(Buf& out)
    {
        expect_lparen();
        const Token& tok = cur();
        const OpInfo& op = lookup(tok);
        ++pos_;
        if (op.imm != Imm::Block) {
            Buf self;
            instr_imm(op, self);
            while (is_lparen())
                folded(out);
            expect_rparen();
            put_bytes(out, self);
            return;
        }
        auto lbl = opt_id();
        Buf bt = blocktype();
        if (tok.text == "try") {
            legacy_try_folded(out, bt, lbl);
            return;
        }
        if (tok.text == "if") {
            while (is_lparen() && !at_group("then"))
                folded(out);
            out.push_back(0x04);
            put_bytes(out, bt);
            fn_->labels.push_back(lbl);
            open("then");
            instrs(out);
            expect_rparen();
            if (at_group("else")) {
                pos_ += 2;
                out.push_back(0x05);
                instrs(out);
                expect_rparen();
            }
            fn_->labels.pop_back();
            expect_rparen();
            out.push_back(0x0B);
            return;
        }
        out.push_back(static_cast<std::uint8_t>(op.code));
        put_bytes(out, bt);
        if (tok.text == "try_table")
            catches(out);
        fn_->labels.push_back(lbl);
        instrs(out);
        fn_->labels.pop_back();
        expect_rparen();
        out.push_back(0x0B);
    }

    // An expression up to the closing parenthesis, with its end opcode.
    Buf expr()
    {
        FuncCtx ctx;
        FuncCtx* saved = fn_;
        if (!fn_)
            fn_ = &ctx;
        Buf out;
        instrs(out);
        out.push_back(0x0B);
        fn_ = saved;
        return out;
    }

    // One folded instruction as an expression (offset/item abbreviations).
    Buf folded_expr()
    {
        FuncCtx ctx;
        FuncCtx* saved = fn_;
        fn_ = &ctx;
        Buf out;
        folded(out);
        out.push_back(0x0B);
        fn_ = saved;
        return out;
    }

    // ---- module fields --------------------------------------------------

    void inline_exports(std::uint8_t kind, std::uint32_t index)
    {
        while (at_group("export")) {
            pos_ += 2;
            std::string name = name_tok();
            expect_rparen();
            put_name(exports_, name);
            exports_.push_back(kind);
            put_u(exports_, index);
            ++n_exports_;
        }
    }

    // `(import "m" "n")` inside a definition; returns false when absent.
    bool inline_import(std::string& module, std::string& name)
    {
        if (!at_group("import"))
            return false;
        pos_ += 2;
        module = name_tok();
        name = name_tok();
        expect_rparen();
        return true;
    }

    void begin_import(const std::string& module, const std::string& name, std::uint8_t kind)
    {
        put_name(imports_, module);
        put_name(imports_, name);
        imports_.push_back(kind);
        ++n_imports_;
    }

    bool addrtype_i64()
    {
        if (is_atom("i64")) {
            ++pos_;
            return true;
        }
        if (is_atom("i32"))
            ++pos_;
        return false;
    }

    struct Limits {
        std::uint64_t min = 0;
        std::optional<std::uint64_t> max;
        bool i64 = false;
        bool shared = false;
        std::optional<std::uint32_t> page_log2;
    };

    void put_limits(Buf& out, const Limits& l)
    {
        std::uint8_t flags = (l.max ? 1 : 0) | (l.shared ? 2 : 0) | (l.i64 ? 4 : 0) | (l.page_log2 ? 8 : 0);
        out.push_back(flags);
        put_u(out, l.min);
        if (l.max)
            put_u(out, *l.max);
        if (l.page_log2)
            put_u(out, *l.page_log2);
    }

    void limits(Limits& l)
    {
        // Limits past the address type's range are a validation error, not
        // a parse error (memory.wast, table.wast).
        l.min = nat(UINT64_MAX);
        if (is_nat_atom(cur()))
            l.max = nat(UINT64_MAX);
    }

    std::optional<std::uint32_t> pagesize()
    {
        if (!at_group("pagesize"))
            return std::nullopt;
        pos_ += 2;
        std::uint64_t v = nat(UINT64_MAX);
        if (v == 0 || (v & (v - 1)) != 0)
            fail("invalid custom page size");
        expect_rparen();
        return static_cast<std::uint32_t>(std::countr_zero(v));
    }

    // memtype after the address type: limits shared? pagesize?
    void memtype(Limits& l)
    {
        limits(l);
        if (is_atom("shared")) {
            l.shared = true;
            ++pos_;
        } else if (is_atom("unshared")) {
            ++pos_;
        }
        l.page_log2 = pagesize();
    }

    void func_field()
    {
        pos_ += 2;
        opt_id();
        std::uint32_t index = func_index_++;
        inline_exports(0, index);
        std::string m, n;
        if (inline_import(m, n)) {
            Signature sig = typeuse(true);
            expect_rparen();
            begin_import(m, n, 0x00);
            put_u(imports_, sig.type_index);
            return;
        }
        Signature sig = typeuse(true);
        put_u(func_sec_, sig.type_index);
        ++n_funcs_;

        FuncCtx ctx;
        for (std::size_t i = 0; i < sig.param_names.size(); ++i) {
            if (sig.param_names[i]) {
                if (ctx.locals.count(*sig.param_names[i]))
                    fail("duplicate local $" + *sig.param_names[i]);
                ctx.locals.emplace(*sig.param_names[i], ctx.nlocals);
            }
            ++ctx.nlocals;
        }
        std::vector<Buf> local_types;
        while (at_group("local")) {
            pos_ += 2;
            if (cur().kind == Kind::Id) {
                const Token& where = cur();
                std::string id = t_[pos_++].text;
                if (ctx.locals.count(id))
                    fail_at(where, "duplicate local $" + id);
                ctx.locals.emplace(id, ctx.nlocals);
                local_types.push_back(valtype());
                ++ctx.nlocals;
                expect_rparen();
                continue;
            }
            while (!is_rparen()) {
                local_types.push_back(valtype());
                ++ctx.nlocals;
            }
            ++pos_;
        }
        fn_ = &ctx;
        Buf body;
        instrs(body);
        fn_ = nullptr;
        expect_rparen();

        Buf code;
        // Runs of equal local types are one entry.
        std::vector<std::pair<std::uint32_t, const Buf*>> runs;
        for (auto& lt : local_types) {
            if (!runs.empty() && *runs.back().second == lt)
                ++runs.back().first;
            else
                runs.push_back({ 1, &lt });
        }
        put_u(code, runs.size());
        for (auto& [count, type] : runs) {
            put_u(code, count);
            put_bytes(code, *type);
        }
        put_bytes(code, body);
        code.push_back(0x0B);
        put_u(code_sec_, code.size());
        put_bytes(code_sec_, code);
        ++n_code_;
    }

    void table_field()
    {
        pos_ += 2;
        opt_id();
        std::uint32_t index = table_index_++;
        inline_exports(1, index);
        std::string m, n;
        bool imported = inline_import(m, n);
        Limits l;
        l.i64 = addrtype_i64();
        if (!imported && at_reftype()) {
            // reftype (elem ...): limits from the element count.
            Buf rt;
            reftype(rt);
            if (!at_group("elem"))
                fail("unexpected token");
            pos_ += 2;
            Elem e;
            e.mode = 0;
            e.table = index;
            e.reftype = rt;
            if (at_var()) {
                while (at_var()) {
                    Buf ex;
                    ex.push_back(0xD2);
                    put_u(ex, var(funcs_));
                    ex.push_back(0x0B);
                    e.exprs.push_back(std::move(ex));
                }
            } else {
                elem_exprs(e);
            }
            expect_rparen();
            expect_rparen();
            l.min = e.exprs.size();
            l.max = l.min;
            e.offset.push_back(l.i64 ? 0x42 : 0x41);
            e.offset.push_back(0x00);
            e.offset.push_back(0x0B);
            put_bytes(table_sec_, rt);
            put_limits(table_sec_, l);
            ++n_tables_;
            put_elem(e);
            return;
        }
        limits(l);
        Buf rt;
        reftype(rt);
        if (imported) {
            expect_rparen();
            begin_import(m, n, 0x01);
            put_bytes(imports_, rt);
            put_limits(imports_, l);
            return;
        }
        if (!is_rparen()) {
            Buf init = expr();
            expect_rparen();
            table_sec_.push_back(0x40);
            table_sec_.push_back(0x00);
            put_bytes(table_sec_, rt);
            put_limits(table_sec_, l);
            put_bytes(table_sec_, init);
        } else {
            ++pos_;
            put_bytes(table_sec_, rt);
            put_limits(table_sec_, l);
        }
        ++n_tables_;
    }

    void memory_field()
    {
        pos_ += 2;
        opt_id();
        std::uint32_t index = mem_index_++;
        inline_exports(2, index);
        std::string m, n;
        bool imported = inline_import(m, n);
        Limits l;
        l.i64 = addrtype_i64();
        if (!imported && !is_nat_atom(cur())) {
            // pagesize? (data string*)
            l.page_log2 = pagesize();
            if (!at_group("data"))
                fail("unexpected token");
            pos_ += 2;
            std::string bytes;
            while (cur().kind == Kind::String)
                bytes += t_[pos_++].text;
            expect_rparen();
            expect_rparen();
            std::uint64_t page = std::uint64_t{ 1 } << (l.page_log2 ? *l.page_log2 : 16);
            l.min = (bytes.size() + page - 1) / page;
            l.max = l.min;
            put_limits(mem_sec_, l);
            ++n_mems_;
            data_sec_.push_back(index == 0 ? 0x00 : 0x02);
            if (index != 0)
                put_u(data_sec_, index);
            data_sec_.push_back(l.i64 ? 0x42 : 0x41);
            data_sec_.push_back(0x00);
            data_sec_.push_back(0x0B);
            put_name(data_sec_, bytes);
            ++n_data_;
            return;
        }
        memtype(l);
        expect_rparen();
        if (imported) {
            begin_import(m, n, 0x02);
            put_limits(imports_, l);
            return;
        }
        put_limits(mem_sec_, l);
        ++n_mems_;
    }

    void globaltype(Buf& out)
    {
        if (at_group("mut")) {
            pos_ += 2;
            put_bytes(out, valtype());
            out.push_back(1);
            expect_rparen();
        } else {
            put_bytes(out, valtype());
            out.push_back(0);
        }
    }

    void global_field()
    {
        pos_ += 2;
        opt_id();
        std::uint32_t index = global_index_++;
        inline_exports(3, index);
        std::string m, n;
        bool imported = inline_import(m, n);
        Buf gt;
        globaltype(gt);
        if (imported) {
            expect_rparen();
            begin_import(m, n, 0x03);
            put_bytes(imports_, gt);
            return;
        }
        Buf init = expr();
        expect_rparen();
        put_bytes(global_sec_, gt);
        put_bytes(global_sec_, init);
        ++n_globals_;
    }

    void tag_field()
    {
        pos_ += 2;
        opt_id();
        std::uint32_t index = tag_index_++;
        inline_exports(4, index);
        std::string m, n;
        bool imported = inline_import(m, n);
        Signature sig = typeuse(true); // parameter names are allowed and unused
        expect_rparen();
        if (imported) {
            begin_import(m, n, 0x04);
            imports_.push_back(0x00);
            put_u(imports_, sig.type_index);
            return;
        }
        tag_sec_.push_back(0x00);
        put_u(tag_sec_, sig.type_index);
        ++n_tags_;
    }

    void import_field()
    {
        pos_ += 2;
        std::string m = name_tok();
        std::string n = name_tok();
        expect_lparen();
        if (cur().kind != Kind::Atom)
            fail("unexpected token");
        std::string kind = cur().text;
        ++pos_;
        opt_id();
        if (kind == "func") {
            Signature sig = typeuse(true);
            begin_import(m, n, 0x00);
            put_u(imports_, sig.type_index);
            ++func_index_;
        } else if (kind == "table") {
            Limits l;
            l.i64 = addrtype_i64();
            limits(l);
            Buf rt;
            reftype(rt);
            begin_import(m, n, 0x01);
            put_bytes(imports_, rt);
            put_limits(imports_, l);
            ++table_index_;
        } else if (kind == "memory") {
            Limits l;
            l.i64 = addrtype_i64();
            memtype(l);
            begin_import(m, n, 0x02);
            put_limits(imports_, l);
            ++mem_index_;
        } else if (kind == "global") {
            Buf gt;
            globaltype(gt);
            begin_import(m, n, 0x03);
            put_bytes(imports_, gt);
            ++global_index_;
        } else if (kind == "tag") {
            Signature sig = typeuse(true);
            begin_import(m, n, 0x04);
            imports_.push_back(0x00);
            put_u(imports_, sig.type_index);
            ++tag_index_;
        } else {
            fail("unexpected token");
        }
        expect_rparen();
        expect_rparen();
    }

    void export_field()
    {
        pos_ += 2;
        std::string name = name_tok();
        expect_lparen();
        if (cur().kind != Kind::Atom)
            fail("unexpected token");
        std::string kind = cur().text;
        ++pos_;
        std::uint8_t k;
        std::uint32_t index;
        if (kind == "func")
            k = 0, index = var(funcs_);
        else if (kind == "table")
            k = 1, index = var(tables_);
        else if (kind == "memory")
            k = 2, index = var(mems_);
        else if (kind == "global")
            k = 3, index = var(globals_);
        else if (kind == "tag")
            k = 4, index = var(tags_);
        else
            fail("unexpected token");
        expect_rparen();
        expect_rparen();
        put_name(exports_, name);
        exports_.push_back(k);
        put_u(exports_, index);
        ++n_exports_;
    }

    void start_field()
    {
        pos_ += 2;
        if (start_)
            fail("multiple start sections");
        start_ = var(funcs_);
        expect_rparen();
    }

    // elemexpr*: `(item instr*)` or one folded instruction each.
    void elem_exprs(Elem& e)
    {
        while (is_lparen()) {
            if (at_group("item")) {
                pos_ += 2;
                e.exprs.push_back(expr());
                expect_rparen();
            } else {
                e.exprs.push_back(folded_expr());
            }
        }
    }

    // An offset: `(offset instr*)` or one folded instruction.
    Buf offset_expr()
    {
        if (at_group("offset")) {
            pos_ += 2;
            Buf b = expr();
            expect_rparen();
            return b;
        }
        if (!is_lparen())
            fail("unexpected token");
        return folded_expr();
    }

    void elem_field()
    {
        pos_ += 2;
        opt_id();
        Elem e;
        bool table_use = false;
        if (is_nat_atom(cur()) && at(pos_ + 1).kind == Kind::LParen) {
            // The MVP form `(elem tableidx offset funcidx*)`, still written
            // by the threads proposal's tests.
            e.table = u32();
            table_use = true;
            e.mode = 0;
            e.offset = offset_expr();
            e.func_indices = true;
            while (at_var())
                e.funcs.push_back(var(funcs_));
            expect_rparen();
            put_elem(e);
            return;
        }
        if (is_atom("declare")) {
            ++pos_;
            e.mode = 2;
        } else if (at_group("table")) {
            pos_ += 2;
            e.table = var(tables_);
            expect_rparen();
            table_use = true;
            e.mode = 0;
            e.offset = offset_expr();
        } else if (at_group("offset") || (is_lparen() && !at_group("ref"))) {
            e.mode = 0;
            e.offset = offset_expr();
        }
        // elemlist
        if (is_atom("func")) {
            ++pos_;
            e.func_indices = true;
            while (at_var())
                e.funcs.push_back(var(funcs_));
        } else if (at_reftype()) {
            reftype(e.reftype);
            elem_exprs(e);
        } else if (e.mode == 0 && !table_use) {
            e.func_indices = true;
            while (at_var())
                e.funcs.push_back(var(funcs_));
        } else {
            fail("unexpected token");
        }
        expect_rparen();
        put_elem(e);
    }

    void put_elem(const Elem& e)
    {
        Buf& o = elem_sec_;
        if (e.func_indices) {
            if (e.mode == 0 && e.table == 0) {
                o.push_back(0x00);
                put_bytes(o, e.offset);
            } else if (e.mode == 0) {
                o.push_back(0x02);
                put_u(o, e.table);
                put_bytes(o, e.offset);
                o.push_back(0x00);
            } else {
                o.push_back(e.mode == 1 ? 0x01 : 0x03);
                o.push_back(0x00);
            }
            put_u(o, e.funcs.size());
            for (auto f : e.funcs)
                put_u(o, f);
        } else {
            bool funcref = e.reftype.size() == 1 && e.reftype[0] == 0x70;
            if (e.mode == 0 && e.table == 0 && funcref) {
                o.push_back(0x04);
                put_bytes(o, e.offset);
            } else if (e.mode == 0) {
                o.push_back(0x06);
                put_u(o, e.table);
                put_bytes(o, e.offset);
                put_bytes(o, e.reftype);
            } else {
                o.push_back(e.mode == 1 ? 0x05 : 0x07);
                put_bytes(o, e.reftype);
            }
            put_u(o, e.exprs.size());
            for (auto& x : e.exprs)
                put_bytes(o, x);
        }
        ++n_elems_;
    }

    void data_field()
    {
        pos_ += 2;
        opt_id();
        bool active = false;
        std::uint32_t mem = 0;
        Buf offset;
        if (at_group("memory")) {
            pos_ += 2;
            mem = var(mems_);
            expect_rparen();
            active = true;
            offset = offset_expr();
        } else if (is_nat_atom(cur()) && at(pos_ + 1).kind == Kind::LParen) {
            // The MVP form `(data memidx offset string*)`.
            mem = u32();
            active = true;
            offset = offset_expr();
        } else if (is_lparen()) {
            active = true;
            offset = offset_expr();
        }
        std::string bytes;
        while (cur().kind == Kind::String)
            bytes += t_[pos_++].text;
        expect_rparen();
        if (!active) {
            data_sec_.push_back(0x01);
        } else if (mem == 0) {
            data_sec_.push_back(0x00);
            put_bytes(data_sec_, offset);
        } else {
            data_sec_.push_back(0x02);
            put_u(data_sec_, mem);
            put_bytes(data_sec_, offset);
        }
        put_name(data_sec_, bytes);
        ++n_data_;
    }

    void field()
    {
        std::size_t close = lx_.match[pos_];
        const std::string& kw = at(pos_ + 1).text;
        if (kw == "type" || kw == "rec")
            pos_ = close + 1;
        else if (kw == "func")
            func_field();
        else if (kw == "table")
            table_field();
        else if (kw == "memory")
            memory_field();
        else if (kw == "global")
            global_field();
        else if (kw == "tag")
            tag_field();
        else if (kw == "import")
            import_field();
        else if (kw == "export")
            export_field();
        else if (kw == "start")
            start_field();
        else if (kw == "elem")
            elem_field();
        else if (kw == "data")
            data_field();
        else
            fail("unknown module field");
        if (pos_ != close + 1)
            fail_at(at(pos_ < close ? pos_ : close), "unexpected token");
    }

    Buf assemble()
    {
        Buf out = { 0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00 };
        if (type_groups_)
            put_section(out, 1, type_groups_, type_sec_);
        if (n_imports_)
            put_section(out, 2, n_imports_, imports_);
        if (n_funcs_)
            put_section(out, 3, n_funcs_, func_sec_);
        if (n_tables_)
            put_section(out, 4, n_tables_, table_sec_);
        if (n_mems_)
            put_section(out, 5, n_mems_, mem_sec_);
        if (n_tags_)
            put_section(out, 13, n_tags_, tag_sec_);
        if (n_globals_)
            put_section(out, 6, n_globals_, global_sec_);
        if (n_exports_)
            put_section(out, 7, n_exports_, exports_);
        if (start_) {
            Buf b;
            put_u(b, *start_);
            out.push_back(8);
            put_u(out, b.size());
            put_bytes(out, b);
        }
        if (n_elems_)
            put_section(out, 9, n_elems_, elem_sec_);
        if (uses_data_count_) {
            Buf b;
            put_u(b, n_data_);
            out.push_back(12);
            put_u(out, b.size());
            put_bytes(out, b);
        }
        if (n_code_)
            put_section(out, 10, n_code_, code_sec_);
        if (n_data_)
            put_section(out, 11, n_data_, data_sec_);
        return out;
    }

    const Lexed& lx_;
    const std::vector<Token>& t_;
    std::size_t begin_, end_;
    std::size_t pos_ = 0;

    Space types_{ "type", {}, 0 };
    Space funcs_{ "function", {}, 0 };
    Space tables_{ "table", {}, 0 };
    Space mems_{ "memory", {}, 0 };
    Space globals_{ "global", {}, 0 };
    Space tags_{ "tag", {}, 0 };
    Space elems_{ "elem segment", {}, 0 };
    Space datas_{ "data segment", {}, 0 };

    std::vector<TypeEntry> type_entries_;
    FuncCtx* fn_ = nullptr;

    std::uint32_t func_index_ = 0, table_index_ = 0, mem_index_ = 0, global_index_ = 0, tag_index_ = 0;

    Buf type_sec_, imports_, func_sec_, table_sec_, mem_sec_, tag_sec_, global_sec_, exports_, elem_sec_, code_sec_, data_sec_;
    std::uint32_t type_groups_ = 0, n_imports_ = 0, n_funcs_ = 0, n_tables_ = 0, n_mems_ = 0, n_tags_ = 0, n_globals_ = 0,
                  n_exports_ = 0, n_elems_ = 0, n_code_ = 0, n_data_ = 0;
    std::optional<std::uint32_t> start_;
    bool uses_data_count_ = false;
};

} // namespace

std::vector<std::uint8_t> encode_module(const Lexed& lexed, std::size_t begin, std::size_t end)
{
    return Encoder(lexed, begin, end).run();
}

} // namespace sashfold::wast::detail
