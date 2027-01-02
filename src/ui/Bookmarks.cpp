#include "ui/Bookmarks.h"

#include "core/Base64.h"
#include "core/Json.h"

#include <algorithm>
#include <cstdio>
#include <span>
#include <utility>

namespace sashfold::ui {

namespace {

constexpr std::size_t max_depth = 64;
constexpr std::size_t max_nodes = 200000;

BookmarkNode const* find_in(BookmarkNode const& node, std::uint64_t id)
{
    if (node.id == id)
        return &node;
    for (BookmarkNode const& child : node.children) {
        if (BookmarkNode const* const found = find_in(child, id))
            return found;
    }
    return nullptr;
}

BookmarkNode const* find_url_in(BookmarkNode const& node, std::string_view url)
{
    if (!node.folder && node.url == url)
        return &node;
    for (BookmarkNode const& child : node.children) {
        if (BookmarkNode const* const found = find_url_in(child, url))
            return found;
    }
    return nullptr;
}

BookmarkNode const* parent_in(BookmarkNode const& node, std::uint64_t id)
{
    for (BookmarkNode const& child : node.children) {
        if (child.id == id)
            return &node;
        if (BookmarkNode const* const found = parent_in(child, id))
            return found;
    }
    return nullptr;
}

std::size_t count_in(BookmarkNode const& node)
{
    std::size_t count = node.folder || node.separator ? 0 : 1;
    for (BookmarkNode const& child : node.children)
        count += count_in(child);
    return count;
}

std::string json_quoted(std::string_view text)
{
    std::string out = "\"";
    for (char const ch : text) {
        auto const c = static_cast<unsigned char>(ch);
        if (c == '"')
            out += "\\\"";
        else if (c == '\\')
            out += "\\\\";
        else if (c == '\n')
            out += "\\n";
        else if (c == '\r')
            out += "\\r";
        else if (c == '\t')
            out += "\\t";
        else if (c < 0x20) {
            char buffer[8];
            std::snprintf(buffer, sizeof buffer, "\\u%04x", static_cast<unsigned>(c));
            out += buffer;
        } else {
            out += ch;
        }
    }
    out += '"';
    return out;
}

std::string base64_of(std::string const& bytes)
{
    return base64_encode(std::span<std::uint8_t const>(reinterpret_cast<std::uint8_t const*>(bytes.data()), bytes.size()));
}

void write_nodes(std::string& out, std::vector<BookmarkNode> const& nodes, int depth)
{
    std::string const indent(static_cast<std::size_t>(depth) * 2, ' ');
    out += "[";
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        BookmarkNode const& node = nodes[i];
        out += i == 0 ? "\n" : ",\n";
        if (node.separator) {
            out += indent + "  { \"separator\": true }";
            continue;
        }
        out += indent + "  { \"title\": " + json_quoted(node.title);
        if (node.added != 0)
            out += ", \"added\": " + std::to_string(node.added);
        if (node.folder) {
            out += ", \"children\": ";
            write_nodes(out, node.children, depth + 2);
        } else {
            out += ", \"url\": " + json_quoted(node.url);
            if (!node.icon.empty())
                out += ", \"icon\": " + json_quoted(base64_of(node.icon));
        }
        out += " }";
    }
    out += nodes.empty() ? "]" : "\n" + indent + "]";
}

std::string html_escaped(std::string_view text)
{
    std::string out;
    for (char const c : text) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        default: out += c;
        }
    }
    return out;
}

void write_netscape(std::string& out, std::vector<BookmarkNode> const& nodes, int depth)
{
    std::string const indent(static_cast<std::size_t>(depth) * 4, ' ');
    for (BookmarkNode const& node : nodes) {
        if (node.separator) {
            out += indent + "<HR>\n";
        } else if (node.folder) {
            out += indent + "<DT><H3 ADD_DATE=\"" + std::to_string(node.added) + "\">" + html_escaped(node.title) + "</H3>\n";
            out += indent + "<DL><p>\n";
            write_netscape(out, node.children, depth + 1);
            out += indent + "</DL><p>\n";
        } else {
            out += indent + "<DT><A HREF=\"" + html_escaped(node.url) + "\" ADD_DATE=\"" + std::to_string(node.added) + "\"";
            if (!node.icon.empty())
                out += " ICON=\"data:image/png;base64," + base64_of(node.icon) + "\"";
            out += ">" + html_escaped(node.title) + "</A>\n";
        }
    }
}

// The few references a bookmarks file's words and addresses hold.
std::string html_unescaped(std::string_view text)
{
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '&') {
            out += text[i];
            continue;
        }
        std::size_t const end = text.find(';', i);
        if (end == std::string_view::npos || end - i > 10) {
            out += '&';
            continue;
        }
        std::string_view const name = text.substr(i + 1, end - i - 1);
        if (name == "amp")
            out += '&';
        else if (name == "lt")
            out += '<';
        else if (name == "gt")
            out += '>';
        else if (name == "quot")
            out += '"';
        else if (name == "apos")
            out += '\'';
        else if (name.size() > 1 && name[0] == '#') {
            unsigned long code = 0;
            bool const hex = name[1] == 'x' || name[1] == 'X';
            for (std::size_t k = hex ? 2 : 1; k < name.size(); ++k) {
                char const c = name[k];
                int const digit = c >= '0' && c <= '9' ? c - '0'
                    : hex && c >= 'a' && c <= 'f'      ? c - 'a' + 10
                    : hex && c >= 'A' && c <= 'F'      ? c - 'A' + 10
                                                       : -1;
                if (digit < 0 || code > 0x10FFFF) {
                    code = 0x110000;
                    break;
                }
                code = code * (hex ? 16 : 10) + static_cast<unsigned long>(digit);
            }
            if (code == 0 || code > 0x10FFFF) {
                out += '&';
                continue;
            }
            // UTF-8.
            if (code < 0x80) {
                out += static_cast<char>(code);
            } else if (code < 0x800) {
                out += static_cast<char>(0xC0 | (code >> 6));
                out += static_cast<char>(0x80 | (code & 0x3F));
            } else if (code < 0x10000) {
                out += static_cast<char>(0xE0 | (code >> 12));
                out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (code & 0x3F));
            } else {
                out += static_cast<char>(0xF0 | (code >> 18));
                out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
                out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (code & 0x3F));
            }
        } else {
            out += '&';
            continue;
        }
        i = end;
    }
    return out;
}

char lowered(char c)
{
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

// An attribute's value out of a tag's text, by its name in any case.
std::optional<std::string> attribute_of(std::string_view tag, std::string_view name)
{
    for (std::size_t i = 0; i + name.size() < tag.size(); ++i) {
        bool const boundary = i == 0 || tag[i - 1] == ' ' || tag[i - 1] == '\t' || tag[i - 1] == '\n' || tag[i - 1] == '\r';
        if (!boundary)
            continue;
        bool same = true;
        for (std::size_t k = 0; k < name.size() && same; ++k)
            same = lowered(tag[i + k]) == lowered(name[k]);
        if (!same)
            continue;
        std::size_t at = i + name.size();
        while (at < tag.size() && (tag[at] == ' ' || tag[at] == '\t'))
            ++at;
        if (at >= tag.size() || tag[at] != '=')
            continue;
        ++at;
        while (at < tag.size() && (tag[at] == ' ' || tag[at] == '\t'))
            ++at;
        if (at >= tag.size())
            return std::string();
        if (tag[at] == '"' || tag[at] == '\'') {
            char const quote = tag[at];
            std::size_t const end = tag.find(quote, at + 1);
            if (end == std::string_view::npos)
                return std::nullopt;
            return html_unescaped(tag.substr(at + 1, end - at - 1));
        }
        std::size_t end = at;
        while (end < tag.size() && tag[end] != ' ' && tag[end] != '\t' && tag[end] != '\n' && tag[end] != '\r')
            ++end;
        return html_unescaped(tag.substr(at, end - at));
    }
    return std::nullopt;
}

bool tag_is(std::string_view tag, std::string_view name)
{
    if (tag.size() < name.size())
        return false;
    for (std::size_t i = 0; i < name.size(); ++i) {
        if (lowered(tag[i]) != lowered(name[i]))
            return false;
    }
    return tag.size() == name.size() || tag[name.size()] == ' ' || tag[name.size()] == '\t' || tag[name.size()] == '\n'
        || tag[name.size()] == '\r' || tag[name.size()] == '/';
}

std::int64_t number_of(std::optional<std::string> const& text)
{
    if (!text)
        return 0;
    std::int64_t value = 0;
    for (char const c : *text) {
        if (c < '0' || c > '9' || value > 99999999999999LL)
            return 0;
        value = value * 10 + (c - '0');
    }
    return value;
}

}

Bookmarks::Bookmarks()
{
    m_bar.id = bar_id;
    m_bar.folder = true;
    m_bar.title = "Bookmarks bar";
    m_other.id = other_id;
    m_other.folder = true;
    m_other.title = "Other bookmarks";
}

BookmarkNode const* Bookmarks::find(std::uint64_t id) const
{
    if (BookmarkNode const* const found = find_in(m_bar, id))
        return found;
    return find_in(m_other, id);
}

BookmarkNode* Bookmarks::find_mutable(std::uint64_t id)
{
    return const_cast<BookmarkNode*>(find(id));
}

BookmarkNode const* Bookmarks::find_url(std::string_view url) const
{
    if (BookmarkNode const* const found = find_url_in(m_bar, url))
        return found;
    return find_url_in(m_other, url);
}

BookmarkNode const* Bookmarks::parent_of(std::uint64_t id) const
{
    if (BookmarkNode const* const found = parent_in(m_bar, id))
        return found;
    return parent_in(m_other, id);
}

BookmarkNode* Bookmarks::parent_of_mutable(std::uint64_t id)
{
    return const_cast<BookmarkNode*>(parent_of(id));
}

std::size_t Bookmarks::count() const
{
    return count_in(m_bar) + count_in(m_other);
}

std::uint64_t Bookmarks::add_bookmark(std::uint64_t folder, std::string title, std::string url, std::int64_t added,
    std::optional<std::size_t> at)
{
    BookmarkNode* const parent = find_mutable(folder);
    if (!parent || !parent->folder || url.empty())
        return 0;
    if (m_import) {
        if (m_import->urls.contains(url)) {
            ++m_import->already;
            return 0;
        }
        coming_into(*parent);
    }
    BookmarkNode node;
    node.id = m_next_id++;
    node.title = std::move(title);
    node.url = std::move(url);
    node.added = added;
    std::size_t const place = std::min(at.value_or(parent->children.size()), parent->children.size());
    std::uint64_t const id = node.id;
    parent->children.insert(parent->children.begin() + static_cast<std::ptrdiff_t>(place), std::move(node));
    touch();
    return id;
}

std::uint64_t Bookmarks::add_folder(std::uint64_t folder, std::string title, std::optional<std::size_t> at)
{
    BookmarkNode* const parent = find_mutable(folder);
    if (!parent || !parent->folder)
        return 0;
    if (m_import) {
        for (BookmarkNode const& child : parent->children) {
            if (child.folder && child.title == title && m_import->folders.contains(child.id))
                return child.id;
        }
        coming_into(*parent);
        m_import->made.push_back(m_next_id);
    }
    BookmarkNode node;
    node.id = m_next_id++;
    node.folder = true;
    node.title = std::move(title);
    std::size_t const place = std::min(at.value_or(parent->children.size()), parent->children.size());
    std::uint64_t const id = node.id;
    parent->children.insert(parent->children.begin() + static_cast<std::ptrdiff_t>(place), std::move(node));
    touch();
    return id;
}

std::uint64_t Bookmarks::add_separator(std::uint64_t folder, std::optional<std::size_t> at)
{
    BookmarkNode* const parent = find_mutable(folder);
    if (!parent || !parent->folder)
        return 0;
    // (Among what was here before an import, one goes in only between two
    // things that came: it waits for the second.)
    if (m_import && m_import->had_children.contains(folder)) {
        if (m_import->came_into.contains(folder))
            m_import->separator_due.insert(folder);
        return 0;
    }
    BookmarkNode node;
    node.id = m_next_id++;
    node.separator = true;
    std::size_t const place = std::min(at.value_or(parent->children.size()), parent->children.size());
    std::uint64_t const id = node.id;
    parent->children.insert(parent->children.begin() + static_cast<std::ptrdiff_t>(place), std::move(node));
    touch();
    return id;
}

bool Bookmarks::remove(std::uint64_t id)
{
    BookmarkNode* const parent = parent_of_mutable(id);
    if (!parent)
        return false;
    auto const where = std::find_if(parent->children.begin(), parent->children.end(),
        [id](BookmarkNode const& child) { return child.id == id; });
    if (where == parent->children.end())
        return false;
    m_removed = Removed { std::move(*where), parent->id, static_cast<std::size_t>(where - parent->children.begin()) };
    parent->children.erase(where);
    touch();
    return true;
}

std::string Bookmarks::removed_name() const
{
    if (!m_removed)
        return {};
    if (m_removed->node.separator)
        return "the separator";
    return !m_removed->node.title.empty() ? m_removed->node.title : m_removed->node.url;
}

bool Bookmarks::undo_remove()
{
    if (!m_removed)
        return false;
    // Back into the folder it was in, or the other bookmarks when that
    // folder has gone since.
    BookmarkNode* parent = find_mutable(m_removed->parent);
    if (!parent || !parent->folder)
        parent = &m_other;
    std::size_t const place = std::min(m_removed->at, parent->children.size());
    parent->children.insert(parent->children.begin() + static_cast<std::ptrdiff_t>(place), std::move(m_removed->node));
    m_removed.reset();
    touch();
    return true;
}

bool Bookmarks::sort_by_name(std::uint64_t folder)
{
    return arrange(folder, BookmarkOrder::Name);
}

std::vector<BookmarkNode const*> Bookmarks::in_order(std::uint64_t folder, BookmarkOrder order, VisitCount const& visits) const
{
    std::vector<BookmarkNode const*> out;
    BookmarkNode const* const node = find(folder);
    if (!node || !node->folder)
        return out;
    auto const name_of = [](BookmarkNode const& n) {
        std::string text = !n.title.empty() ? n.title : n.url;
        for (char& c : text)
            c = lowered(c);
        return text;
    };
    auto const visits_of = [&visits](BookmarkNode const& n) { return visits && !n.folder ? visits(n.url) : std::uint64_t { 0 }; };
    std::vector<BookmarkNode const*> group;
    auto const flush = [&] {
        switch (order) {
        case BookmarkOrder::Arranged:
            break;
        case BookmarkOrder::Name:
            std::stable_sort(group.begin(), group.end(), [&](BookmarkNode const* a, BookmarkNode const* b) {
                if (a->folder != b->folder)
                    return a->folder;
                return name_of(*a) < name_of(*b);
            });
            break;
        case BookmarkOrder::Newest:
        case BookmarkOrder::Oldest:
            // One whose date is not known comes after all whose date is.
            std::stable_sort(group.begin(), group.end(), [&](BookmarkNode const* a, BookmarkNode const* b) {
                if ((a->added == 0) != (b->added == 0))
                    return b->added == 0;
                return order == BookmarkOrder::Newest ? a->added > b->added : a->added < b->added;
            });
            break;
        case BookmarkOrder::MostVisited:
            // Folders first, as they stood: a folder is not gone to.
            std::stable_sort(group.begin(), group.end(), [&](BookmarkNode const* a, BookmarkNode const* b) {
                if (a->folder != b->folder)
                    return a->folder;
                return visits_of(*a) > visits_of(*b);
            });
            break;
        }
        out.insert(out.end(), group.begin(), group.end());
        group.clear();
    };
    for (BookmarkNode const& child : node->children) {
        if (child.separator) {
            flush();
            out.push_back(&child);
        } else {
            group.push_back(&child);
        }
    }
    flush();
    return out;
}

bool Bookmarks::arrange(std::uint64_t folder, BookmarkOrder order, VisitCount const& visits)
{
    BookmarkNode* const node = find_mutable(folder);
    if (!node || !node->folder)
        return false;
    std::vector<BookmarkNode const*> const wanted = in_order(folder, order, visits);
    std::vector<BookmarkNode> arranged;
    arranged.reserve(wanted.size());
    BookmarkNode const* const first = node->children.data();
    for (BookmarkNode const* const one : wanted)
        arranged.push_back(std::move(node->children[static_cast<std::size_t>(one - first)]));
    node->children = std::move(arranged);
    touch();
    return true;
}

std::vector<BookmarkNode const*> Bookmarks::path_of(std::uint64_t id) const
{
    std::vector<BookmarkNode const*> path;
    for (BookmarkNode const* parent = parent_of(id); parent; parent = parent_of(parent->id))
        path.insert(path.begin(), parent);
    return path;
}

std::vector<Bookmarks::Found> Bookmarks::search(std::string_view words) const
{
    std::string needle(words);
    for (char& c : needle)
        c = lowered(c);
    std::vector<Found> found;
    if (needle.empty())
        return found;
    auto const holds = [&](std::string const& text) {
        std::string lower = text;
        for (char& c : lower)
            c = lowered(c);
        return lower.find(needle) != std::string::npos;
    };
    std::vector<BookmarkNode const*> path;
    auto const walk = [&](auto const& self, BookmarkNode const& folder) -> void {
        path.push_back(&folder);
        for (BookmarkNode const& child : folder.children) {
            if (child.folder)
                self(self, child);
            else if (holds(child.title) || holds(child.url))
                found.push_back(Found { &child, path });
        }
        path.pop_back();
    };
    walk(walk, m_bar);
    walk(walk, m_other);
    return found;
}

bool Bookmarks::rename(std::uint64_t id, std::string title)
{
    BookmarkNode* const node = find_mutable(id);
    if (!node || id == bar_id || id == other_id)
        return false;
    node->title = std::move(title);
    touch();
    return true;
}

bool Bookmarks::set_url(std::uint64_t id, std::string url)
{
    BookmarkNode* const node = find_mutable(id);
    if (!node || node->folder || node->separator || url.empty())
        return false;
    node->url = std::move(url);
    touch();
    return true;
}

bool Bookmarks::set_icon(std::uint64_t id, std::string png)
{
    BookmarkNode* const node = find_mutable(id);
    if (!node || node->folder || node->separator)
        return false;
    if (node->icon == png)
        return true;
    node->icon = std::move(png);
    touch();
    return true;
}

bool Bookmarks::move(std::uint64_t id, std::uint64_t to_folder, std::size_t at)
{
    BookmarkNode* const from = parent_of_mutable(id);
    BookmarkNode const* const moving = find(id);
    BookmarkNode const* const target = find(to_folder);
    if (!from || !moving || !target || !target->folder)
        return false;
    // Not into itself, nor into anything below itself.
    if (find_in(*moving, to_folder))
        return false;
    auto const where = std::find_if(from->children.begin(), from->children.end(),
        [id](BookmarkNode const& child) { return child.id == id; });
    std::size_t const was = static_cast<std::size_t>(where - from->children.begin());
    BookmarkNode node = std::move(*where);
    from->children.erase(where);
    // The target is looked up again: taking the node out may have moved it.
    BookmarkNode* const into = find_mutable(to_folder);
    std::size_t place = at;
    if (into == from && was < at)
        --place; // `at` counted the node itself
    place = std::min(place, into->children.size());
    into->children.insert(into->children.begin() + static_cast<std::ptrdiff_t>(place), std::move(node));
    touch();
    return true;
}

std::uint64_t Bookmarks::copy(std::uint64_t id, std::uint64_t to_folder, std::size_t at)
{
    BookmarkNode const* const original = find(id);
    BookmarkNode const* const target = find(to_folder);
    if (!original || id == bar_id || id == other_id || !target || !target->folder)
        return 0;
    // Taken whole before anything changes: the copy may go into the very
    // folder it is a copy of.
    BookmarkNode made = *original;
    std::function<void(BookmarkNode&)> const renumber = [&](BookmarkNode& node) {
        node.id = m_next_id++;
        for (BookmarkNode& child : node.children)
            renumber(child);
    };
    renumber(made);
    std::uint64_t const made_id = made.id;
    BookmarkNode* const into = find_mutable(to_folder);
    std::size_t const place = std::min(at, into->children.size());
    into->children.insert(into->children.begin() + static_cast<std::ptrdiff_t>(place), std::move(made));
    touch();
    return made_id;
}

void Bookmarks::replace_with(Bookmarks other)
{
    std::uint64_t const changes = m_changes;
    BookmarksBarMode const mode = m_bar_mode;
    BookmarksBarLook const look = m_bar_look;
    BookmarksBarNames const names = m_bar_names;
    int const kept = m_backups_kept;
    *this = std::move(other);
    m_bar_mode = mode;
    m_bar_look = look;
    m_bar_names = names;
    m_backups_kept = kept;
    m_removed.reset();
    m_changes = changes + 1;
}

void Bookmarks::set_bar_mode(BookmarksBarMode mode)
{
    if (m_bar_mode == mode)
        return;
    m_bar_mode = mode;
    touch();
}

void Bookmarks::set_bar_look(BookmarksBarLook look)
{
    if (m_bar_look == look)
        return;
    m_bar_look = look;
    touch();
}

void Bookmarks::set_bar_names(BookmarksBarNames names)
{
    if (m_bar_names == names)
        return;
    m_bar_names = names;
    touch();
}

void Bookmarks::set_backups_kept(int count)
{
    count = std::clamp(count, 1, 365);
    if (m_backups_kept == count)
        return;
    m_backups_kept = count;
    touch();
}

std::string Bookmarks::to_json() const
{
    std::string out = "{\n  \"version\": 1,\n  \"bar-shown\": ";
    out += m_bar_mode == BookmarksBarMode::Always ? "\"always\"" : m_bar_mode == BookmarksBarMode::NewTab ? "\"new-tab\"" : "\"never\"";
    // (Said only when they are not as they begin: a file that says nothing
    // of them reads as it always did.)
    if (m_bar_look != BookmarksBarLook::IconsAndNames)
        out += std::string(",\n  \"bar-look\": ") + (m_bar_look == BookmarksBarLook::IconsOnly ? "\"icons\"" : "\"names\"");
    if (m_bar_names != BookmarksBarNames::Medium)
        out += std::string(",\n  \"bar-names\": ") + (m_bar_names == BookmarksBarNames::Short ? "\"short\"" : "\"long\"");
    if (m_backups_kept != 10)
        out += ",\n  \"backups-kept\": " + std::to_string(m_backups_kept);
    out += ",\n  \"bar\": ";
    write_nodes(out, m_bar.children, 1);
    out += ",\n  \"other\": ";
    write_nodes(out, m_other.children, 1);
    out += "\n}\n";
    return out;
}

std::optional<Bookmarks> Bookmarks::from_json(std::string_view text)
{
    std::optional<JsonValue> const parsed = JsonValue::parse(text);
    if (!parsed || !parsed->is_object())
        return std::nullopt;
    JsonValue const* const bar = parsed->get("bar");
    JsonValue const* const other = parsed->get("other");
    if ((bar && !bar->is_array()) || (other && !other->is_array()) || (!bar && !other))
        return std::nullopt;
    Bookmarks out;
    std::size_t nodes = 0;
    auto const read = [&](auto const& self, JsonValue const& list, BookmarkNode& into, std::size_t depth) -> void {
        if (depth > max_depth)
            return;
        for (JsonValue const& value : list.as_array()) {
            if (!value.is_object() || ++nodes > max_nodes)
                continue;
            BookmarkNode node;
            node.id = out.m_next_id++;
            if (JsonValue const* const line = value.get("separator"); line && line->is_bool() && line->as_bool()) {
                node.separator = true;
                into.children.push_back(std::move(node));
                continue;
            }
            if (JsonValue const* const title = value.get("title"); title && title->is_string())
                node.title = title->as_string();
            if (JsonValue const* const added = value.get("added"); added && added->is_number() && added->as_number() > 0)
                node.added = added->as_whole<std::int64_t>();
            if (JsonValue const* const children = value.get("children"); children && children->is_array()) {
                node.folder = true;
                self(self, *children, node, depth + 1);
            } else {
                JsonValue const* const url = value.get("url");
                if (!url || !url->is_string() || url->as_string().empty())
                    continue;
                node.url = url->as_string();
                if (JsonValue const* const icon = value.get("icon"); icon && icon->is_string()) {
                    if (std::optional<std::vector<std::uint8_t>> const bytes = base64_decode(icon->as_string()))
                        node.icon.assign(bytes->begin(), bytes->end());
                }
            }
            into.children.push_back(std::move(node));
        }
    };
    if (bar)
        read(read, *bar, out.m_bar, 0);
    if (other)
        read(read, *other, out.m_other, 0);
    if (JsonValue const* const shown = parsed->get("bar-shown"); shown && shown->is_string()) {
        if (shown->as_string() == "new-tab")
            out.m_bar_mode = BookmarksBarMode::NewTab;
        else if (shown->as_string() == "never")
            out.m_bar_mode = BookmarksBarMode::Never;
    }
    if (JsonValue const* const look = parsed->get("bar-look"); look && look->is_string()) {
        if (look->as_string() == "icons")
            out.m_bar_look = BookmarksBarLook::IconsOnly;
        else if (look->as_string() == "names")
            out.m_bar_look = BookmarksBarLook::NamesOnly;
    }
    if (JsonValue const* const names = parsed->get("bar-names"); names && names->is_string()) {
        if (names->as_string() == "short")
            out.m_bar_names = BookmarksBarNames::Short;
        else if (names->as_string() == "long")
            out.m_bar_names = BookmarksBarNames::Long;
    }
    if (JsonValue const* const kept = parsed->get("backups-kept"); kept && kept->is_number())
        out.m_backups_kept = std::clamp(kept->as_whole<int>(), 1, 365);
    out.m_changes = 0;
    return out;
}

std::string Bookmarks::to_netscape_html() const
{
    std::string out = "<!DOCTYPE NETSCAPE-Bookmark-file-1>\n"
                      "<!-- This is an automatically generated file.\n"
                      "     It will be read and overwritten.\n"
                      "     DO NOT EDIT! -->\n"
                      "<META HTTP-EQUIV=\"Content-Type\" CONTENT=\"text/html; charset=UTF-8\">\n"
                      "<TITLE>Bookmarks</TITLE>\n"
                      "<H1>Bookmarks</H1>\n"
                      "<DL><p>\n";
    out += "    <DT><H3 ADD_DATE=\"0\" PERSONAL_TOOLBAR_FOLDER=\"true\">" + html_escaped(m_bar.title) + "</H3>\n";
    out += "    <DL><p>\n";
    write_netscape(out, m_bar.children, 2);
    out += "    </DL><p>\n";
    write_netscape(out, m_other.children, 1);
    out += "</DL><p>\n";
    return out;
}

void Bookmarks::coming_into(BookmarkNode& parent)
{
    if (!m_import)
        return;
    if (m_import->separator_due.erase(parent.id) > 0) {
        BookmarkNode between;
        between.id = m_next_id++;
        between.separator = true;
        parent.children.push_back(std::move(between));
    }
    m_import->came_into.insert(parent.id);
}

Bookmarks::Importing::Importing(Bookmarks& tree)
    : m_tree(tree)
{
    if (tree.m_import)
        return;
    m_began = true;
    Import& import = tree.m_import.emplace();
    auto const note = [&import](auto const& self, BookmarkNode const& node) -> void {
        if (node.folder) {
            import.folders.insert(node.id);
            if (!node.children.empty())
                import.had_children.insert(node.id);
            for (BookmarkNode const& child : node.children)
                self(self, child);
        } else if (!node.separator) {
            import.urls.insert(node.url);
        }
    };
    note(note, tree.m_bar);
    note(note, tree.m_other);
}

Bookmarks::Importing::~Importing()
{
    if (!m_began)
        return;
    Import const import = std::move(*m_tree.m_import);
    m_tree.m_import.reset();
    m_tree.m_already_here = import.already;
    // The folders made that got nothing, where things were left out: the
    // last made first, so that one inside another goes before it.
    if (import.already > 0) {
        for (auto made = import.made.rbegin(); made != import.made.rend(); ++made) {
            BookmarkNode const* const folder = m_tree.find(*made);
            BookmarkNode* const parent = folder && folder->children.empty() ? m_tree.parent_of_mutable(*made) : nullptr;
            if (parent)
                std::erase_if(parent->children, [made](BookmarkNode const& child) { return child.id == *made; });
        }
        m_tree.touch();
    }
}

std::size_t Bookmarks::import_tree(Bookmarks const& other)
{
    Importing const importing(*this);
    std::size_t nodes = 0;
    std::size_t came = 0;
    auto const copy = [&](auto const& self, BookmarkNode const& from, std::uint64_t into, std::size_t depth) -> void {
        for (BookmarkNode const& child : from.children) {
            if (depth > max_depth || ++nodes > max_nodes)
                return;
            if (child.separator) {
                add_separator(into);
            } else if (child.folder) {
                std::size_t const made_before = m_import->made.size();
                std::uint64_t const folder = add_folder(into, child.title);
                if (folder == 0)
                    continue;
                if (m_import->made.size() != made_before) {
                    if (BookmarkNode* const node = find_mutable(folder))
                        node->added = child.added;
                }
                self(self, child, folder, depth + 1);
            } else if (std::uint64_t const made = add_bookmark(into, child.title, child.url, child.added); made != 0) {
                ++came;
                if (!child.icon.empty())
                    set_icon(made, child.icon);
            }
        }
    };
    copy(copy, other.m_bar, bar_id, 0);
    copy(copy, other.m_other, other_id, 0);
    touch();
    return came;
}

std::size_t Bookmarks::import_netscape_html(std::string_view html)
{
    // A scan of tags in order, as every reader of this format does it: the
    // file is not well-formed HTML and is not meant to be. An <H3> names the
    // folder the next <DL> opens; </DL> closes it; an <A> is a bookmark in
    // the folder open at that point.
    Importing const importing(*this);
    std::vector<std::uint64_t> open; // the folders open, outermost first; 0 for one that is not kept
    std::optional<std::string> pending_title;
    bool pending_is_bar = false;
    std::int64_t pending_added = 0;
    std::size_t came = 0;
    std::size_t nodes = 0;
    std::size_t at = 0;
    while (at < html.size()) {
        std::size_t const open_at = html.find('<', at);
        if (open_at == std::string_view::npos)
            break;
        if (html.substr(open_at, 4) == "<!--") {
            std::size_t const end = html.find("-->", open_at + 4);
            at = end == std::string_view::npos ? html.size() : end + 3;
            continue;
        }
        // The tag ends at the first > that is not inside a quoted value: an
        // address may hold one.
        std::size_t close_at = std::string_view::npos;
        char quote = 0;
        for (std::size_t i = open_at + 1; i < html.size(); ++i) {
            char const c = html[i];
            if (quote != 0) {
                if (c == quote)
                    quote = 0;
            } else if (c == '"' || c == '\'') {
                quote = c;
            } else if (c == '>') {
                close_at = i;
                break;
            }
        }
        if (close_at == std::string_view::npos)
            break;
        std::string_view const tag = html.substr(open_at + 1, close_at - open_at - 1);
        at = close_at + 1;
        auto const text_until = [&](std::string_view closing) {
            // The words up to the closing tag, which this format always writes.
            std::string lower;
            std::size_t end = at;
            while (end < html.size()) {
                std::size_t const next = html.find('<', end);
                if (next == std::string_view::npos) {
                    end = html.size();
                    break;
                }
                std::string_view const rest = html.substr(next + 1, closing.size());
                bool same = rest.size() == closing.size();
                for (std::size_t k = 0; k < closing.size() && same; ++k)
                    same = lowered(rest[k]) == closing[k];
                if (same) {
                    end = next;
                    break;
                }
                end = next + 1;
            }
            std::string const words = html_unescaped(html.substr(at, end - at));
            at = end;
            return words;
        };
        if (tag_is(tag, "h3")) {
            pending_is_bar = attribute_of(tag, "PERSONAL_TOOLBAR_FOLDER").value_or("") == "true";
            pending_added = number_of(attribute_of(tag, "ADD_DATE"));
            pending_title = text_until("/h3");
        } else if (tag_is(tag, "dl")) {
            if (open.size() >= max_depth) {
                open.push_back(0);
            } else if (open.empty() && !pending_title) {
                open.push_back(other_id); // the file's own outermost list
            } else if (pending_is_bar) {
                open.push_back(bar_id);
            } else {
                std::uint64_t const parent = open.empty() ? other_id : open.back();
                std::uint64_t made = 0;
                if (parent != 0 && ++nodes <= max_nodes) {
                    std::size_t const made_before = m_import->made.size();
                    made = add_folder(parent, pending_title.value_or(""));
                    // (A folder that was here keeps its own date.)
                    if (BookmarkNode* const node = m_import->made.size() != made_before ? find_mutable(made) : nullptr)
                        node->added = pending_added;
                }
                open.push_back(made);
            }
            pending_title.reset();
            pending_is_bar = false;
        } else if (tag_is(tag, "/dl")) {
            if (!open.empty())
                open.pop_back();
        } else if (tag_is(tag, "hr")) {
            // A separator, in the folder open at this point.
            std::uint64_t const parent = open.empty() ? other_id : open.back();
            if (parent != 0 && ++nodes <= max_nodes)
                add_separator(parent);
        } else if (tag_is(tag, "a")) {
            std::optional<std::string> const href = attribute_of(tag, "HREF");
            std::int64_t const added = number_of(attribute_of(tag, "ADD_DATE"));
            std::optional<std::string> const icon = attribute_of(tag, "ICON");
            std::string const title = text_until("/a");
            std::uint64_t const parent = open.empty() ? other_id : open.back();
            // A query another browser runs in place of a bookmark is not one here.
            if (!href || href->empty() || href->starts_with("place:") || parent == 0 || ++nodes > max_nodes)
                continue;
            std::uint64_t const made = add_bookmark(parent, title, *href, added);
            if (made == 0)
                continue;
            ++came;
            constexpr std::string_view png_prefix = "data:image/png;base64,";
            if (icon && icon->starts_with(png_prefix)) {
                if (std::optional<std::vector<std::uint8_t>> const bytes = base64_decode(std::string_view(*icon).substr(png_prefix.size())))
                    set_icon(made, std::string(bytes->begin(), bytes->end()));
            }
        }
    }
    return came;
}

}
