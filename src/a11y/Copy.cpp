#include "a11y/Copy.h"

#include "core/Wire.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>

namespace sashfold::a11y {

namespace {

struct RectWords {
    Rect is;
    template<typename Wire> void fields(Wire& wire) { wire(is.x, is.y, is.width, is.height); }
};
struct RangeWords {
    std::uint32_t from = 0;
    std::uint32_t to = 0;
    template<typename Wire> void fields(Wire& wire) { wire(from, to); }
};
struct RelationWords {
    Relation relation = Relation::LabelledBy;
    std::vector<NodeId> nodes;
    template<typename Wire> void fields(Wire& wire)
    {
        wire.word(relation, Relation::OwnedBy);
        wire(nodes);
    }
};

// A member that the wire has as words of another type.
template<typename Words, typename Wire, typename Member, typename To, typename From>
void through(Wire& wire, Member& member, To const& to, From const& from)
{
    Words words {};
    if constexpr (!Wire::reads)
        words = to(member);
    wire(words);
    if constexpr (Wire::reads)
        member = from(std::move(words));
}

// How many bytes at the start of it are one character that the system's bus
// takes (UTF-8, and no zero); 0 for none.
std::size_t character(std::string_view text)
{
    auto const at = [&](std::size_t i) { return i < text.size() ? static_cast<std::uint8_t>(text[i]) : std::uint8_t { 0 }; };
    auto const more = [&](std::size_t i) { return (at(i) & 0xC0) == 0x80; };
    std::uint8_t const first = at(0);
    if (first < 0x80)
        return first != 0;
    if (first >= 0xC2 && first < 0xE0)
        return more(1) ? 2 : 0;
    if ((first & 0xF0) == 0xE0)
        return more(1) && more(2) && !(first == 0xE0 && at(1) < 0xA0) && !(first == 0xED && at(1) >= 0xA0) ? 3 : 0;
    if (first >= 0xF0 && first < 0xF5)
        return more(1) && more(2) && more(3) && !(first == 0xF0 && at(1) < 0x90) && !(first == 0xF4 && at(1) >= 0x90) ? 4 : 0;
    return 0;
}

// Every text of a node.
template<typename Each> void texts(NodeData& node, Each const& each)
{
    for (std::string* const text : { &node.tag, &node.dom_id, &node.name, &node.description, &node.role_description, &node.drop_effect, &node.grabbed,
             &node.braille_label, &node.braille_role_description, &node.key_shortcuts, &node.placeholder, &node.autocomplete, &node.has_popup, &node.current,
             &node.live, &node.relevant, &node.container_live, &node.container_relevant, &node.invalid, &node.sort, &node.url, &node.language,
             &node.value_text, &node.text })
        each(*text);
    for (std::string& action : node.actions)
        each(action);
}

// Every node that a node names, itself and its parent first.
template<typename Each> void names(NodeData& node, Each const& each)
{
    each(node.id);
    each(node.parent);
    for (std::vector<NodeId>* const some : { &node.children, &node.header_cells })
        std::ranges::for_each(*some, each);
    for (auto& [relation, nodes] : node.relations)
        std::ranges::for_each(nodes, each);
}

// Where nothing on a page is.
bool sensible(Rect const& rect)
{
    constexpr float far = 1e9f;
    return std::ranges::all_of(std::initializer_list<float> { rect.x, rect.y, rect.width, rect.height },
        [](float value) { return std::isfinite(value) && std::abs(value) <= far; });
}

// Whether what is under the root is a tree; `reached` is how many it has.
bool is_tree(Snapshot const& all, std::size_t& reached)
{
    NodeData const* const root = all.find(all.root);
    if (!root || root->parent != 0)
        return false;
    // (A node that names its parent rightly and is a child of it once has
    // one place. That it is not above itself is seen from the root, which is
    // nobody's child: nothing that is reached from there is reached twice.)
    std::vector<NodeData const*> open { root };
    while (!open.empty()) {
        NodeData const& node = *open.back();
        open.pop_back();
        ++reached;
        std::vector<NodeId> children = node.children;
        std::ranges::sort(children);
        if (std::ranges::adjacent_find(children) != children.end())
            return false;
        for (NodeId const id : children) {
            NodeData const* const child = all.find(id);
            if (!child || child->parent != node.id)
                return false;
            open.push_back(child);
        }
    }
    return true;
}

}

void mend(std::string& text)
{
    std::string_view const all = text;
    std::size_t good = 0;
    while (good < all.size()) {
        std::size_t const size = character(all.substr(good));
        if (size == 0)
            break;
        good += size;
    }
    if (good == all.size())
        return;
    std::string mended(all.substr(0, good));
    for (std::size_t i = good; i < all.size();) {
        std::size_t const size = character(all.substr(i));
        mended += size == 0 ? std::string_view("\xEF\xBF\xBD") : all.substr(i, size);
        i += std::max<std::size_t>(size, 1);
    }
    text = std::move(mended);
}

template<typename Wire> void NodeWords::fields(Wire& wire)
{
    wire(is.id, is.parent, is.children);
    wire.word(is.role, static_cast<Role>(role_count - 1));
    wire.word(is.kind, NodeData::Kind::LineBreak);
    wire(is.tag, is.dom_id, is.name, is.description);
    wire.word(is.name_from, Semantics::NameSource::Value);
    wire(is.states, is.level, is.pos_in_set, is.set_size, is.role_description, is.drop_effect, is.grabbed, is.braille_label, is.braille_role_description,
        is.key_shortcuts, is.placeholder, is.autocomplete, is.has_popup, is.current, is.live, is.relevant, is.atomic, is.container_live,
        is.container_relevant, is.container_atomic);
    wire.word(is.container_role, static_cast<Role>(role_count - 1));
    wire(is.invalid, is.sort, is.url, is.language, is.value_now, is.value_min, is.value_max, is.value_step, is.value_text, is.text);
    through<std::optional<RangeWords>>(
        wire, is.text_selection, [](auto const& range) { return range ? std::optional(RangeWords { range->first, range->second }) : std::nullopt; },
        [](auto words) { return words ? std::optional(std::pair(words->from, words->to)) : std::nullopt; });
    wire(is.caret, is.row_count, is.column_count, is.aria_row_count, is.aria_column_count, is.aria_row_index, is.aria_column_index, is.aria_row_span,
        is.aria_column_span, is.row_index, is.column_index, is.row_span, is.column_span, is.header_cells);
    through<std::vector<RelationWords>>(
        wire, is.relations,
        [](auto const& relations) {
            std::vector<RelationWords> words;
            for (auto const& [relation, nodes] : relations)
                words.push_back({ relation, nodes });
            return words;
        },
        [](auto words) {
            std::vector<std::pair<Relation, std::vector<NodeId>>> relations;
            for (RelationWords& one : words)
                relations.emplace_back(one.relation, std::move(one.nodes));
            return relations;
        });
    through<std::optional<RectWords>>(
        wire, is.bounds, [](auto const& rect) { return rect ? std::optional(RectWords { *rect }) : std::nullopt; },
        [](auto words) { return words ? std::optional(words->is) : std::nullopt; });
    wire(is.actions);
    if constexpr (Wire::reads) {
        if (is.bounds && !sensible(*is.bounds))
            wire.refuse();
    }
}

template<typename Wire> void EventWords::fields(Wire& wire)
{
    wire.word(is.type, Event::Type::TreeChanged);
    wire(is.node);
    wire.word(is.state, State::Count_);
    wire(is.on, is.offset, is.text, is.politeness, is.notification);
}

std::vector<std::uint8_t> encode(Change const& change)
{
    WireWriter writer;
    writer(change);
    return writer.take();
}

std::optional<Change> decode_change(std::vector<std::uint8_t> const& bytes)
{
    WireReader reader(bytes.data(), bytes.size());
    Change change;
    reader(change);
    return reader.whole() ? std::optional(std::move(change)) : std::nullopt;
}

// --- The page's side ---

std::optional<Change> Teller::news(PageEnd& page)
{
    // (The events first: what they tell of is in a snapshot no older.)
    std::vector<Event> events = page.take_events();
    std::shared_ptr<Snapshot const> const now = page.snapshot();
    if (!now || now->root == 0 || (now == m_told && events.empty()))
        return std::nullopt;
    Change change;
    change.root = now->root;
    change.generation = now->generation;
    for (Event& event : events)
        change.events.push_back({ std::move(event) });
    if (now != m_told) {
        // A node that has not changed is the same one in both.
        for (auto const& [id, node] : now->nodes) {
            auto const was = m_told ? m_told->nodes.find(id) : now->nodes.end();
            if (!m_told || was == m_told->nodes.end() || was->second != node)
                change.nodes.push_back({ *node });
        }
        if (m_told) {
            for (auto const& [id, node] : m_told->nodes) {
                if (!now->nodes.contains(id))
                    change.gone.push_back(id);
            }
        }
        m_told = now;
    }
    return change;
}

// --- The window's side ---

Copy::Copy(std::uint64_t page, std::function<void(std::uint64_t, Question const&)> send)
    : m_page(page << page_bits)
    , m_send(std::move(send))
{
}

bool Copy::take(Change change)
{
    bool good = true;
    auto const known_as = [&](NodeId& id) {
        good = good && id >> page_bits == 0;
        if (id != 0)
            id |= m_page;
    };
    known_as(change.root);
    std::ranges::for_each(change.gone, known_as);
    for (EventWords& event : change.events) {
        known_as(event.is.node);
        mend(event.is.text);
        mend(event.is.politeness);
    }
    std::shared_ptr<Snapshot const> const was = snapshot();
    auto now = std::make_shared<Snapshot>();
    if (was)
        now->nodes = was->nodes;
    now->root = change.root;
    now->generation = change.generation;
    for (NodeId const id : change.gone)
        now->nodes.erase(id);
    for (NodeWords& words : change.nodes) {
        auto node = std::make_shared<NodeData>(std::move(words.is));
        names(*node, known_as);
        texts(*node, mend);
        good = good && node->id != 0;
        now->nodes[node->id] = std::move(node);
    }
    std::size_t reached = 0;
    if (!good || !is_tree(*now, reached) || reached != now->nodes.size())
        return false;
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (m_over)
        return true;
    m_snapshot = std::move(now);
    // (As many as the bridge keeps for a page of this process.)
    constexpr std::size_t most = 4096;
    if (m_events.size() + change.events.size() > most) {
        m_events.assign(1, Event { Event::Type::TreeChanged, 0 });
    } else {
        for (EventWords& event : change.events)
            m_events.push_back(std::move(event.is));
    }
    return true;
}

void Copy::take_reply(std::uint64_t number, Reply reply)
{
    std::function<void(Reply)> done;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        if (auto found = m_asked.extract(number))
            done = std::move(found.mapped());
    }
    if (!done)
        return;
    std::erase_if(reply.boxes, [](Reply::Box const& box) { return !sensible({ box.x, box.y, box.width, box.height }); });
    for (Reply::Said& one : reply.style) {
        mend(one.name);
        mend(one.value);
    }
    done(std::move(reply));
}

void Copy::end()
{
    std::map<std::uint64_t, std::function<void(Reply)>> never; // let go of past the lock
    std::lock_guard<std::mutex> const lock(m_mutex);
    m_over = true;
    never.swap(m_asked);
}

std::shared_ptr<Snapshot const> Copy::snapshot() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_snapshot;
}

std::vector<Event> Copy::take_events()
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return std::exchange(m_events, {});
}

bool Copy::ask(Question question, std::function<void(Reply)> done)
{
    constexpr NodeId own = (NodeId { 1 } << page_bits) - 1;
    question.node &= own;
    for (Question::Run& run : question.runs)
        run.node &= own;
    std::uint64_t number = 0;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        if (m_over)
            return false;
        number = ++m_last;
        // (A page that answers nothing is not asked without end.)
        constexpr std::size_t most = 256;
        if (done && m_asked.size() >= most)
            m_asked.erase(m_asked.begin());
        if (done)
            m_asked.emplace(number, std::move(done));
    }
    m_send(number, question);
    return true;
}

}
