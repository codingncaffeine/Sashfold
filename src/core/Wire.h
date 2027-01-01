#pragma once

// Values as bytes and back, for what one part of the browser tells another
// across a line that only bytes cross. A message is a struct whose
// `fields(wire)` names its members in order; the same list writes and reads.
//
// What is read may come from a process nobody vouches for: every length is
// held against what is there before anything is made of it, a byte that stands
// for no value is refused, and one that failed gives nothing more.

#include <array>
#include <concepts>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace sashfold {

class WireWriter {
public:
    static constexpr bool reads = false;

    template<typename... Values> void operator()(Values const&... values) { (put(values), ...); }
    // An enum whose last value is `last`.
    template<typename Word> void word(Word const& value, Word) { put(static_cast<std::underlying_type_t<Word>>(value)); }

    std::vector<std::uint8_t> take() { return std::move(m_bytes); }

    // What a struct that may hold others of its own kind makes as its fields
    // are named (WireReader::Nested).
    struct Nested {
        explicit Nested(WireWriter&) { }
    };

private:
    template<typename Value> void put(Value const& value)
    {
        if constexpr (std::same_as<Value, bool>) {
            m_bytes.push_back(value ? 1 : 0);
        } else if constexpr (std::integral<Value>) {
            auto rest = static_cast<std::make_unsigned_t<Value>>(value);
            for (std::size_t i = 0; i < sizeof rest; ++i)
                m_bytes.push_back(static_cast<std::uint8_t>(static_cast<std::uint64_t>(rest) >> (8 * i)));
        } else if constexpr (std::floating_point<Value>) {
            static_assert(sizeof(Value) == 4 || sizeof(Value) == 8);
            std::conditional_t<sizeof(Value) == 4, std::uint32_t, std::uint64_t> bits = 0;
            std::memcpy(&bits, &value, sizeof bits);
            put(bits);
        } else {
            // (The one list of a struct's members serves both ways, so it
            // takes them as something that may change; writing changes none.)
            const_cast<Value&>(value).fields(*this);
        }
    }
    void put(std::string const& text)
    {
        put(static_cast<std::uint32_t>(text.size()));
        m_bytes.insert(m_bytes.end(), text.begin(), text.end());
    }
    void put(std::u32string const& text)
    {
        put(static_cast<std::uint32_t>(text.size()));
        for (char32_t const unit : text)
            put(static_cast<std::uint32_t>(unit));
    }
    void put(std::u16string const& text)
    {
        put(static_cast<std::uint32_t>(text.size()));
        for (char16_t const unit : text)
            put(static_cast<std::uint16_t>(unit));
    }
    void put(std::vector<std::uint8_t> const& bytes)
    {
        put(static_cast<std::uint32_t>(bytes.size()));
        m_bytes.insert(m_bytes.end(), bytes.begin(), bytes.end());
    }
    template<typename Value> void put(std::optional<Value> const& value)
    {
        put(value.has_value());
        if (value)
            put(*value);
    }
    template<typename Value> void put(std::vector<Value> const& values)
    {
        put(static_cast<std::uint32_t>(values.size()));
        for (Value const& one : values)
            put(one);
    }
    template<typename Value, std::size_t Count> void put(std::array<Value, Count> const& values)
    {
        for (Value const& one : values)
            put(one);
    }
    template<typename Key, typename Value> void put(std::map<Key, Value> const& values)
    {
        put(static_cast<std::uint32_t>(values.size()));
        for (auto const& [key, value] : values) {
            put(key);
            put(value);
        }
    }

    std::vector<std::uint8_t> m_bytes;
};

class WireReader {
public:
    static constexpr bool reads = true;

    WireReader(std::uint8_t const* bytes, std::size_t size)
        : m_next(bytes)
        , m_left(size)
    {
    }

    template<typename... Values> void operator()(Values&... values) { (get(values), ...); }
    template<typename Word> void word(Word& value, Word last)
    {
        std::underlying_type_t<Word> read {};
        get(read);
        if (read < 0 || read > static_cast<std::underlying_type_t<Word>>(last))
            m_good = false;
        else if (m_good)
            value = static_cast<Word>(read);
    }

    // A value that was read and makes no sense where it stands.
    void refuse() { m_good = false; }
    // One level of a struct that holds others of its own kind: past the
    // deepest there may be, which a reader has the stack for, it is refused.
    struct Nested {
        explicit Nested(WireReader& reader)
            : of(reader)
        {
            if (++of.m_depth > deepest)
                of.m_good = false;
        }
        ~Nested() { --of.m_depth; }
        Nested(Nested const&) = delete;
        Nested& operator=(Nested const&) = delete;
        WireReader& of;
    };
    static constexpr int deepest = 2001;

    bool good() const { return m_good; }
    // Read to the last byte, and every one of them made sense.
    bool whole() const { return m_good && m_left == 0; }

private:
    bool has(std::size_t size)
    {
        m_good = m_good && size <= m_left;
        return m_good;
    }
    template<typename Value> void get(Value& value)
    {
        if constexpr (std::same_as<Value, bool>) {
            std::uint8_t byte = 0;
            get(byte);
            m_good = m_good && byte <= 1;
            value = m_good && byte == 1;
        } else if constexpr (std::integral<Value>) {
            value = 0;
            if (!has(sizeof value))
                return;
            std::uint64_t made = 0;
            for (std::size_t i = 0; i < sizeof value; ++i)
                made |= static_cast<std::uint64_t>(m_next[i]) << (8 * i);
            m_next += sizeof value;
            m_left -= sizeof value;
            value = static_cast<Value>(static_cast<std::make_unsigned_t<Value>>(made));
        } else if constexpr (std::floating_point<Value>) {
            std::conditional_t<sizeof(Value) == 4, std::uint32_t, std::uint64_t> bits = 0;
            get(bits);
            std::memcpy(&value, &bits, sizeof bits);
        } else {
            value.fields(*this);
        }
    }
    void get(std::string& text)
    {
        std::uint32_t size = 0;
        get(size);
        text.clear();
        if (!has(size))
            return;
        text.assign(reinterpret_cast<char const*>(m_next), size);
        m_next += size;
        m_left -= size;
    }
    void get(std::u32string& text)
    {
        std::uint32_t size = 0;
        get(size);
        text.clear();
        if (!has(std::size_t { size } * 4))
            return;
        text.reserve(size);
        for (std::uint32_t i = 0; i < size; ++i) {
            std::uint32_t unit = 0;
            get(unit);
            text.push_back(static_cast<char32_t>(unit));
        }
    }
    void get(std::u16string& text)
    {
        std::uint32_t size = 0;
        get(size);
        text.clear();
        if (!has(std::size_t { size } * 2))
            return;
        text.reserve(size);
        for (std::uint32_t i = 0; i < size; ++i, m_next += 2)
            text.push_back(static_cast<char16_t>(m_next[0] | (m_next[1] << 8)));
        m_left -= std::size_t { size } * 2;
    }
    void get(std::vector<std::uint8_t>& bytes)
    {
        std::uint32_t size = 0;
        get(size);
        bytes.clear();
        if (!has(size))
            return;
        bytes.assign(m_next, m_next + size);
        m_next += size;
        m_left -= size;
    }
    template<typename Value> void get(std::optional<Value>& value)
    {
        bool there = false;
        get(there);
        value.reset();
        if (!there || !m_good)
            return;
        Value one {};
        get(one);
        if (m_good)
            value = std::move(one);
    }
    // (Nothing is set aside for a count that is only claimed: a list grows as
    // its members are read, and ends with the bytes.)
    template<typename Value> void get(std::vector<Value>& values)
    {
        std::uint32_t count = 0;
        get(count);
        values.clear();
        for (std::uint32_t i = 0; i < count && has(1); ++i) {
            Value one {};
            get(one);
            if (m_good)
                values.push_back(std::move(one));
        }
    }
    template<typename Value, std::size_t Count> void get(std::array<Value, Count>& values)
    {
        for (Value& one : values)
            get(one);
    }
    template<typename Key, typename Value> void get(std::map<Key, Value>& values)
    {
        std::uint32_t count = 0;
        get(count);
        values.clear();
        for (std::uint32_t i = 0; i < count && has(1); ++i) {
            Key key {};
            Value value {};
            get(key);
            get(value);
            if (m_good)
                m_good = values.emplace(std::move(key), std::move(value)).second; // a key said twice
        }
    }

    std::uint8_t const* m_next;
    std::size_t m_left;
    int m_depth = 0;
    bool m_good = true;
};

// One of several messages, as its place among them (a byte) and its members.
template<typename OneOf> std::vector<std::uint8_t> encode_one_of(OneOf const& message)
{
    static_assert(std::variant_size_v<OneOf> <= 256);
    WireWriter writer;
    writer(static_cast<std::uint8_t>(message.index()));
    std::visit([&writer](auto const& one) { writer(one); }, message);
    return writer.take();
}

template<typename OneOf, std::size_t Index = 0> std::optional<OneOf> decode_kind(std::size_t kind, WireReader& reader)
{
    if constexpr (Index == std::variant_size_v<OneOf>) {
        return std::nullopt;
    } else {
        if (kind != Index)
            return decode_kind<OneOf, Index + 1>(kind, reader);
        std::variant_alternative_t<Index, OneOf> message;
        reader(message);
        return reader.whole() ? std::optional<OneOf>(std::move(message)) : std::nullopt;
    }
}

// Nothing, unless the bytes are one whole message and no more.
template<typename OneOf> std::optional<OneOf> decode_one_of(std::uint8_t const* bytes, std::size_t size)
{
    WireReader reader(bytes, size);
    std::uint8_t kind = 0;
    reader(kind);
    return reader.good() ? decode_kind<OneOf>(kind, reader) : std::nullopt;
}

}
