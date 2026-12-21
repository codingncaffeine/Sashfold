#pragma once

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace sashfold::html {

// The tokenizer's view of the document: a decoded code-point sequence with
// the spec's input-stream preprocessing applied (CRLF and CR normalize to
// LF). Wholly in memory for now; streaming can come later without changing
// this interface.
class InputStream {
public:
    explicit InputStream(std::u32string code_points);

    // Decodes UTF-8 (invalid sequences become U+FFFD) and strips a leading
    // byte-order mark, per the byte-stream layer.
    static InputStream from_utf8(std::string_view);

    std::optional<char32_t> next(); // nullopt at end of stream, repeatable

    std::size_t position() const { return m_position; }
    void seek(std::size_t position) { m_position = position; }

    bool has(std::size_t offset = 0) const { return m_position + offset < end(); }
    char32_t peek(std::size_t offset = 0) const { return m_data[m_position + offset]; }

    // Case-insensitive (ASCII) match of the upcoming characters; consumes nothing.
    bool lookahead_equals_ignoring_case(std::u32string_view) const;
    void advance(std::size_t count) { m_position += count; }

    std::u32string_view remaining() const
    {
        return std::u32string_view(m_data).substr(m_position, end() - m_position);
    }

    // Puts `text` just before the insertion point, where document.write
    // writes while the parser runs (§13.2.3.4): the point starts just
    // before the next character to be consumed and stays after what was
    // inserted, so a script's writes land one after another, in order,
    // and a script that a written script wrote lands after its own end
    // tag, where the tokenizer has got to by then.
    void insert(std::u32string_view text)
    {
        if (m_insertion_point < m_position)
            m_insertion_point = m_position;
        m_data.insert(m_insertion_point, text);
        if (m_limit != no_limit && m_insertion_point <= m_limit)
            m_limit += text.size();
        m_insertion_point += text.size();
    }
    std::size_t insertion_point() const { return std::max(m_insertion_point, m_position); }
    // The insertion point is put just before the next character while a
    // script the parser runs is running, and back afterwards (§13.2.6.4.9):
    // `begin_script` answers what `end_script` is to be given.
    struct ScriptMark {
        std::size_t insertion_point = 0;
        std::size_t size = 0;
    };
    ScriptMark begin_script()
    {
        ScriptMark const mark { insertion_point(), m_data.size() };
        m_insertion_point = m_position;
        return mark;
    }
    // What the script wrote went in before the old point, which moves by it.
    void end_script(ScriptMark const& mark) { m_insertion_point = mark.insertion_point + (m_data.size() - mark.size); }

    // Where reading stops for now, short of the end: what a script wrote is
    // parsed up to its own end and no further while the script still runs
    // (§8.4.3). `no_limit` reads to the end.
    static constexpr std::size_t no_limit = static_cast<std::size_t>(-1);
    std::size_t limit() const { return m_limit; }
    void set_limit(std::size_t limit) { m_limit = limit; }

    // More text at the end of a stream a script is still writing (a parser
    // document.open() made, §8.4.3): its line ends are normalized as the
    // rest were, a CR LF pair split between two writes included.
    void append(std::u32string_view text);
    // Whether more may yet be written. A tokenizer that reaches the end of
    // an open stream waits there instead of reading the end of the file.
    bool open() const { return m_open; }
    void set_open(bool open) { m_open = open; }

private:
    std::u32string m_data;
    std::size_t m_position = 0;
    std::size_t m_insertion_point = 0;
    std::size_t m_limit = no_limit;
    std::size_t end() const { return std::min(m_limit, m_data.size()); }
    bool m_open = false;
    bool m_ended_with_cr = false;
};

}
