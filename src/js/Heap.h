#pragma once

// The script heap: every string, symbol, object and scope a script can
// reach is a Cell the Heap owns, and a precise, non-moving mark-and-sweep
// collector reclaims what nothing reaches. Roots are explicit: the
// interpreter's root stack, every Persistent, the atom table, and whatever
// RootProvider the bindings register (the connected DOM tree, per ADR 0001).
//
// Collection runs inside allocate() once enough has been allocated since
// the last one — so any Value a C++ frame holds across an allocation must
// be rooted, or it may be swept under it. Stress mode collects at EVERY
// allocation and is how the tests find a missing root deterministically.
// A NoCollect scope defers collection for a native that builds several
// cells before it can root them.

#include "js/BigInteger.h"
#include "js/Cell.h"
#include "js/Value.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace sashfold::js {

class Heap;
class Tracer;

class Tracer {
public:
    // A tracer of the heap's own carries that collection's mark; one made
    // on its own (a test asking what a root reaches) marks with a number
    // no collection ever uses.
    explicit Tracer(std::uint32_t mark = standalone_mark)
        : m_mark(mark)
    {
    }
    // Null is fine. An unmarked cell is marked and queued, a few visits
    // later: the cell is asked for now (a prefetch) and looked at once
    // that many others have been asked for, so that the memory brings
    // several of a collection's cells at a time, not one after another.
    void visit(Cell* cell)
    {
        if (cell == nullptr)
            return;
#if defined(__GNUC__)
        __builtin_prefetch(cell);
#endif
        Cell* const due = m_ring[m_at];
        m_ring[m_at] = cell;
        m_at = (m_at + 1) & (ring_size - 1);
        if (due != nullptr)
            reach(due);
    }
    void visit(Value const& value) { visit(value.as_cell()); }
    void visit(PropertyKey const& key) { visit(key.as_cell()); }
    bool marked(Cell const* cell) const { return cell != nullptr && cell->m_mark == m_mark; }

    static constexpr std::uint32_t standalone_mark = 1;

private:
    friend class Heap;
    static constexpr std::size_t ring_size = 16;
    void reach(Cell* cell)
    {
        if (cell->m_mark == m_mark)
            return;
        cell->m_mark = m_mark;
        m_worklist.push_back(cell);
    }
    // Every cell reached is traced, and every cell those show: until
    // nothing is queued and nothing is waiting to be looked at.
    void drain();
    std::uint32_t m_mark;
    std::vector<Cell*> m_worklist;
    Cell* m_ring[ring_size] = {};
    std::size_t m_at = 0;
};

// The longest string a script can make, in code units: 2^30 - 1, a
// gigabyte's worth of characters and two of memory. Every engine has such
// a number (the specification leaves it to them), and what would pass it —
// `s += s` in a loop, a join, a repeat — is a RangeError, "Invalid string
// length", thrown BEFORE the memory is asked for: one doubling of a string
// already gigabytes long is more than any ceiling on the heap can stop.
inline constexpr std::size_t max_string_length = 0x3FFFFFFF;

// An immutable sequence of UTF-16 code units, which is what a JavaScript
// string is (§6.1.4). Lone surrogates are legal and preserved. An atom is
// a string the heap has interned: two atoms with the same contents are the
// same cell, so property names compare by pointer. Atoms are never
// collected, so a string that has been made a key once keeps its atom (a
// plain pointer: the atom outlives it) and is a key the next time with no
// lookup.
class JsString : public Cell {
public:
    explicit JsString(std::u16string data)
        : Cell(CellKind::String)
        , m_data(std::move(data))
        , m_length(m_data.size())
    {
    }
    // A rope: the concatenation of two strings, kept as the two until its
    // code units are asked for, and made flat once then. What every engine
    // makes of `+`, so that a string built by appending in a loop costs its
    // length and not the square of it: each append is a small cell over the
    // two, and the one copy is taken when the whole is read. Its length is
    // known throughout, and it keeps its halves alive until it is flat.
    JsString(JsString* left, JsString* right)
        : Cell(CellKind::String)
        , m_left(left)
        , m_right(right)
        , m_length(left->m_length + right->m_length)
    {
    }

    std::u16string const& data() const { return flat(); }
    std::u16string_view view() const { return flat(); }
    std::size_t length() const { return m_length; }
    bool is_empty() const { return m_length == 0; }
    bool is_atom() const { return m_atom; }
    bool is_rope() const { return m_left != nullptr; } // not yet read
    bool equals(std::u16string_view other) const { return m_length == other.size() && flat() == other; }
    bool equals(JsString const& other) const
    {
        return this == &other || (!(m_atom && other.m_atom) && m_length == other.m_length && flat() == other.flat());
    }
    // WTF-8: a lone surrogate comes out as its three-byte form, for
    // internal use only (the DOM stores WTF-8 too).
    std::string to_utf8() const;
    // The array index this string names, when it is the canonical numeric
    // string of an integer 0 … 2^32 − 2; computed once.
    std::optional<std::uint32_t> as_array_index() const;
    std::size_t hash() const; // computed once
    // The same hash over code units held anywhere: what the heap's recent
    // atoms are found by.
    static std::size_t hash_of(std::u16string_view);

    void trace(Tracer&) override;
    std::size_t size_in_bytes() const override { return sizeof(*this) + m_data.size() * 2; }

private:
    friend class Heap;
    std::u16string const& flat() const
    {
        if (m_left != nullptr)
            flatten();
        return m_data;
    }
    void flatten() const;
    mutable std::u16string m_data;
    mutable JsString* m_left = nullptr; // a rope's halves; null once it is flat
    mutable JsString* m_right = nullptr;
    friend struct MachineLayout; // the offsets the machine code reads (Vm.cpp)
    std::size_t m_length = 0;
    bool m_atom = false;
    JsString* m_atom_of = nullptr; // the atom with these contents, once one was asked for (a string of a heap only)
    mutable bool m_index_known = false;
    mutable bool m_is_index = false;
    mutable std::uint32_t m_index = 0;
    mutable std::size_t m_hash = 0;
    mutable bool m_hash_known = false;
};

class Symbol : public Cell {
public:
    explicit Symbol(JsString* description, bool is_private = false) // may be null: Symbol()
        : Cell(CellKind::Symbol)
        , m_description(description)
        , m_private(is_private)
    {
    }
    JsString* description() const { return m_description; }
    // A Private Name (§6.2.12): the key a class's `#x` becomes. It is
    // never a script value and never enumerated — Object::own_keys skips
    // it — so only code that resolved `#x` through a class body can reach
    // the property it keys.
    bool is_private() const { return m_private; }
    void trace(Tracer& tracer) override { tracer.visit(m_description); }

private:
    JsString* m_description;
    bool m_private;
};

// A BigInt value (§6.1.6.2): immutable, compared by its integer, made
// fresh by every operation that yields one.
class BigInt : public Cell {
public:
    explicit BigInt(BigInteger value)
        : Cell(CellKind::BigInt)
        , m_value(std::move(value))
    {
    }
    BigInteger const& value() const { return m_value; }
    std::size_t size_in_bytes() const override { return sizeof(*this) + m_value.limb_count() * 4; }

private:
    BigInteger m_value;
};

// Something outside the heap that holds cells and must say so at every
// collection: the interpreter (its root stack), the bindings (the
// connected tree's wrappers).
class RootProvider {
public:
    virtual ~RootProvider() = default;
    virtual void trace_roots(Tracer&) = 0;
    // Once marking is done and before anything is freed: let go of what the
    // provider holds weakly and the collection did not reach.
    virtual void clear_weak_roots() { }
    // What the provider holds for its scripts outside the heap, in bytes (a
    // page's document), asked at each collection of a heap with a ceiling.
    virtual std::size_t bytes_held() { return 0; }
};

// Bytes held for a heap's scripts outside its cells and by nothing the heap
// can ask: a message on its way, a blob URL's copy. They count against the
// heap's ceiling for as long as this, or a copy of it, lives; it may be let
// go of on any thread, and after the heap is gone.
class HeldOutside {
public:
    HeldOutside() = default;
    HeldOutside(std::shared_ptr<std::atomic<std::size_t>> count, std::size_t bytes)
        : m_count(std::move(count))
        , m_bytes(bytes)
    {
        if (m_count)
            m_count->fetch_add(m_bytes, std::memory_order_relaxed);
    }
    HeldOutside(HeldOutside const& other)
        : HeldOutside(other.m_count, other.m_bytes)
    {
    }
    HeldOutside(HeldOutside&& other) noexcept
        : m_count(std::move(other.m_count))
        , m_bytes(std::exchange(other.m_bytes, 0))
    {
    }
    HeldOutside& operator=(HeldOutside other) noexcept
    {
        std::swap(m_count, other.m_count);
        std::swap(m_bytes, other.m_bytes);
        return *this;
    }
    ~HeldOutside()
    {
        if (m_count)
            m_count->fetch_sub(m_bytes, std::memory_order_relaxed);
    }

private:
    std::shared_ptr<std::atomic<std::size_t>> m_count;
    std::size_t m_bytes = 0;
};

// The names the runtime looks up on every other operation, interned once
// at heap construction. Add here rather than calling atom("…") in a hot
// path.
struct WellKnownAtoms {
    JsString* empty = nullptr; // ""
    JsString* length = nullptr;
    JsString* prototype = nullptr;
    JsString* constructor = nullptr;
    JsString* name = nullptr;
    JsString* message = nullptr;
    JsString* cause = nullptr;
    JsString* stack = nullptr;
    JsString* value = nullptr;
    JsString* get = nullptr;
    JsString* set = nullptr;
    JsString* writable = nullptr;
    JsString* enumerable = nullptr;
    JsString* configurable = nullptr;
    JsString* to_string = nullptr; // "toString"
    JsString* value_of = nullptr; // "valueOf"
    JsString* to_json = nullptr; // "toJSON"
    JsString* arguments = nullptr;
    JsString* callee = nullptr;
    JsString* caller = nullptr;
    JsString* index = nullptr;
    JsString* input = nullptr;
    JsString* groups = nullptr;
    JsString* last_index = nullptr; // "lastIndex"
    JsString* source = nullptr;
    JsString* flags = nullptr;
    JsString* global = nullptr;
    JsString* undefined = nullptr;
    JsString* null = nullptr;
    JsString* true_ = nullptr;
    JsString* false_ = nullptr;
    JsString* object = nullptr;
    JsString* function = nullptr;
    JsString* number = nullptr;
    JsString* string = nullptr;
    JsString* boolean = nullptr;
    JsString* symbol = nullptr;
    JsString* bigint = nullptr;
    JsString* nan = nullptr; // "NaN"
    JsString* infinity = nullptr; // "Infinity"
    JsString* negative_infinity = nullptr; // "-Infinity"
    JsString* zero = nullptr; // "0"
    JsString* eval = nullptr;
    JsString* default_ = nullptr;
    JsString* proto = nullptr; // "__proto__"
    JsString* anonymous = nullptr; // "anonymous"
    JsString* object_object = nullptr; // "[object Object]"
    JsString* error = nullptr; // "Error"
    JsString* done = nullptr;
    JsString* next = nullptr;
    JsString* description = nullptr;
    JsString* raw = nullptr;
    JsString* then = nullptr;
    JsString* comma = nullptr; // ","

    // Well-known symbols (§6.1.5.1) the runtime consults.
    Symbol* symbol_to_primitive = nullptr;
    Symbol* symbol_to_string_tag = nullptr;
    Symbol* symbol_iterator = nullptr;
    Symbol* symbol_has_instance = nullptr;
    Symbol* symbol_is_concat_spreadable = nullptr;
    Symbol* symbol_match = nullptr;
    Symbol* symbol_match_all = nullptr;
    Symbol* symbol_replace = nullptr;
    Symbol* symbol_search = nullptr;
    Symbol* symbol_split = nullptr;
    Symbol* symbol_species = nullptr;
    Symbol* symbol_unscopables = nullptr;
    Symbol* symbol_async_iterator = nullptr;
    Symbol* symbol_dispose = nullptr;
    Symbol* symbol_async_dispose = nullptr;
};

class Persistent;
class Shape;

// Where cells' storage comes from. A script makes and drops objects by the
// million, and what the general allocator does for that (a short list of
// free blocks a thread, then its bins, joined and split again) was a tenth
// of a script-heavy page's time. Here a block's size is rounded up to a
// class and a chunk of memory holds blocks of one class: taking a block is
// a few instructions, giving one back a few more.
//
// A chunk begins at a multiple of its size and starts with a header that
// names its pool, so a block finds its chunk and its pool from its own
// address. Each chunk keeps the list of its own blocks that were given
// back and counts the ones in use; a class takes from one chunk at a time
// and moves on to another that has room when that one is full. A chunk
// with no block left in use serves any class next, and past a few of
// those kept at hand it goes back to the process's store of chunks, which
// lets the system have its memory.
//
// A heap's pool is used by whichever thread is using the heap, and its
// chunks go back to the store when the heap goes. The shared pool serves
// cells no heap is making, from any thread, under a lock.
class CellPool {
public:
    CellPool() = default;
    ~CellPool();
    CellPool(CellPool const&) = delete;
    CellPool& operator=(CellPool const&) = delete;

    void* take(std::size_t bytes)
    {
        if (bytes > largest) [[unlikely]]
            return take_large(bytes);
        std::size_t const size_class = class_of(bytes);
        if (Chunk* const chunk = m_current[size_class]; chunk != nullptr) {
            if (Free* const block = chunk->free; block != nullptr) {
                chunk->free = block->next;
                ++chunk->live;
                return block;
            }
            if (chunk->unused != chunk->end) {
                void* const block = chunk->unused;
                chunk->unused += size_of_class(size_class);
                ++chunk->live;
                return block;
            }
        }
        return take_from_another(size_class);
    }
    // Back to the pool the block came from.
    static void give(void* block) noexcept;
    static void* take_shared(std::size_t bytes);
    // How many bytes the pool's chunks hold (what a census reads).
    std::size_t bytes_held() const { return m_chunk_count * chunk_size; }

    static constexpr std::size_t chunk_size = std::size_t { 1 } << 16;
    static constexpr std::size_t largest = 2048;

private:
    struct Free {
        Free* next;
    };
    struct Chunk {
        CellPool* pool; // null: one block too large for a class, alone in its storage
        // In its class's list of chunks that have room, or the pool's
        // list of chunks with nothing in use.
        Chunk* next;
        Chunk* previous;
        Free* free; // its blocks that were given back
        char* unused; // its end that was never handed out
        char* end;
        std::uint32_t size_class;
        std::uint32_t live; // its blocks in use
        bool listed; // in its class's list
    };
    static constexpr std::size_t header = 64;
    static_assert(sizeof(Chunk) <= header);
    // Classes: every 16 bytes up to 512, every 64 from there.
    static constexpr std::size_t classes = 57;
    static constexpr std::size_t kept_empty = 16;
    static std::size_t class_of(std::size_t bytes) { return bytes <= 512 ? (bytes + 15) / 16 : 32 + (bytes - 512 + 63) / 64; }
    static std::size_t size_of_class(std::size_t size_class) { return size_class <= 32 ? size_class * 16 : 512 + (size_class - 32) * 64; }
    void* take_from_another(std::size_t size_class);
    static void* take_large(std::size_t bytes);
    void give_to(Chunk& chunk, void* block) noexcept;

    Chunk* m_current[classes] {}; // the chunk each class takes from
    Chunk* m_with_room[classes] {}; // its other chunks that have room
    Chunk* m_empty = nullptr;
    std::size_t m_empty_count = 0;
    std::size_t m_chunk_count = 0;
    bool m_shared = false;
};

class Object;
class ArrayObject;
class Environment;
class ScriptFunction;

// The kinds of cell whose unreachable ones may wait for a later
// collection to be freed (Heap::collect): the engine's own plain ones,
// made by the million, whose destructors give back memory and do nothing
// else. Every other kind is freed by the collection that finds it
// unreachable: a cell that takes itself out of something in its
// destructor (a node's wrapper out of its node) could otherwise be found
// there again after the cells it kept had gone.
template<typename T>
inline constexpr bool sweeps_lazily = false;
template<>
inline constexpr bool sweeps_lazily<JsString> = true;
template<>
inline constexpr bool sweeps_lazily<Object> = true;
template<>
inline constexpr bool sweeps_lazily<ArrayObject> = true;
template<>
inline constexpr bool sweeps_lazily<Environment> = true;
template<>
inline constexpr bool sweeps_lazily<ScriptFunction> = true;

class Heap {
public:
    Heap();
    ~Heap();
    Heap(Heap const&) = delete;
    Heap& operator=(Heap const&) = delete;

    // Makes a cell the heap owns. May collect first (never the new cell).
    // While the cell is being constructed, constructing() names this heap:
    // an object's constructor takes its first shape from it.
    template<typename T, typename... Args>
    T* allocate(Args&&... args)
    {
        maybe_collect();
        Constructing const constructing(*this);
        auto cell = std::make_unique<T>(std::forward<Args>(args)...);
        T* raw = cell.get();
        adopt(std::move(cell), sweeps_lazily<T>);
        return raw;
    }
    // A plain object with room in itself for `slots` property values
    // (Object::inline_room_for says how much it really gets).
    Object* allocate_object(Object* prototype, std::uint32_t slots);
    // The heap whose allocate() is constructing a cell on this thread now.
    static Heap* constructing() { return s_constructing; }
    // Where its cells' storage comes from.
    CellPool& pool() { return m_pool; }
    // A cell that holds others weakly: told by clear_weak() at every
    // collection, once marking is done, for as long as it lives.
    void hold_weakly(Cell* cell) { m_weak_holders.push_back(cell); }
    // Moved by any change to an object that is another's prototype
    // (js/Shape.h): what a cached lookup up a prototype chain was made
    // under, and is good for while it stands.
    std::uint32_t prototype_epoch() const { return m_prototype_epoch; }
    // Where it is kept, for the machine code, which reads it there (js/jit).
    std::uint32_t const* prototype_epoch_place() const { return &m_prototype_epoch; }
    void bump_prototype_epoch() { ++m_prototype_epoch; }
    // The keys a cached lookup up a prototype chain has been made for, as
    // a filter (a key may be in it that no lookup was made for, never the
    // other way): a prototype's change to a key not in it can matter to no
    // cached lookup, and leaves the epoch where it is.
    void note_cached_key(PropertyKey const& key) { m_cached_keys[key_bit(key) >> 6] |= std::uint64_t { 1 } << (key_bit(key) & 63); }
    bool key_cached(PropertyKey const& key) const { return ((m_cached_keys[key_bit(key) >> 6] >> (key_bit(key) & 63)) & 1) != 0; }
    // Whether the last collection reached a cell, this heap's or one no heap
    // adopted (a dictionary's shape): what a weak holder asks of its cells.
    bool reached(Cell const* cell) const { return cell->m_mark == m_mark; }

    JsString* string(std::u16string data);
    JsString* string(std::u16string_view data) { return string(std::u16string(data)); }
    JsString* string(std::string_view utf8); // WTF-8 in, so lone surrogates survive
    JsString* string(char16_t code_unit);
    // A string's code unit as a value (s[i]): an ASCII unit's is the one
    // atom of it, made once, so reading a string's units one at a time
    // makes no garbage; any other unit's a new string, as string() makes.
    JsString* unit_string(char16_t code_unit);
    // The concatenation of two strings: an empty one's other half as it
    // is, a short result copied flat, a long one a rope over the two (see
    // JsString). The caller has checked the length against the ceiling.
    // May collect first: both must be rooted.
    JsString* concat(JsString* left, JsString* right);

    // Interning. The atom with these contents, made if absent; permanent.
    // Never collects, and neither does key() below: a name may be made
    // while a value not yet held anywhere waits beside it.
    JsString* atom(std::u16string_view);
    JsString* atom(std::string_view utf8);
    JsString* atom(JsString*); // the atom for an existing string's contents
    // The same from a thread that is not the heap's own: a script parsed
    // off the page's thread (js/ScriptPreparer.h) interns its names here.
    // Nothing is allocated through the collector and nothing is collected;
    // an atom made this way is kept beside the heap's cells, never swept,
    // and ends with the heap. The table is shared under a lock, so an
    // atom has one cell whichever thread made it first.
    JsString* atom_from_any_thread(std::u16string_view);

    // Property keys: an index when the name is a canonical array index,
    // otherwise the atom.
    PropertyKey key(std::u16string_view);
    PropertyKey key(std::string_view utf8);
    PropertyKey key(JsString*); // a string made a key before: a few field reads, inline below
    // The key a string has been made before, if it has, with nothing made
    // or looked up now: what machine code asks of a key (key() does the rest).
    std::optional<PropertyKey> known_key(JsString*) const;
    PropertyKey key(double); // an index when integral and in range, else the atom of Number::toString
    PropertyKey key(std::uint32_t index); // an index unless it is 2^32 − 1, which is a string name
    // The string form of a key (§7.1.17 on an index); a symbol has none.
    JsString* key_to_string(PropertyKey const&);

    Symbol* symbol(JsString* description);
    Symbol* private_symbol(JsString* description); // a Private Name, described as "#x"
    BigInt* bigint(BigInteger value) { return allocate<BigInt>(std::move(value)); }

    WellKnownAtoms const& atoms() const { return m_well_known; }

    void add_root_provider(RootProvider*);
    void remove_root_provider(RootProvider*);

    // Everything unreachable is freed. (The collections the heap starts
    // by itself free what was made since the one before, and all the rest
    // at every eighth: a cell that outlived one collection mostly outlives
    // the next, and looking at each of them again to find the few that
    // did not is most of a sweep's cost. Those few wait, unreachable and
    // untouched, for the eighth.)
    void collect() { collect(true); }
    // For a host whose page has gone quiet, between two tasks: a collection
    // now if the heap has grown since the last one by enough to be worth it,
    // so that what a page left behind while it loaded does not stand until
    // the next allocation that happens to pass the threshold. Whether one ran.
    bool collect_if_grown();
    bool has_grown() const;
    // Collect at every allocation. For tests; finds unrooted values.
    void set_stress(bool stress) { m_stress = stress; }
    bool stress() const { return m_stress; }

    std::size_t cell_count() const { return m_cells.size() + m_prompt_cells.size(); }
    // The cells `keep` says yes to (a test counting the cells it made
    // apart from the storage's own: shapes, accessor pairs).
    template<typename Keep>
    std::size_t cell_count_if(Keep const& keep) const
    {
        std::size_t count = 0;
        for (std::unique_ptr<Cell> const& cell : m_cells)
            count += keep(*cell) ? 1u : 0u;
        for (std::unique_ptr<Cell> const& cell : m_prompt_cells)
            count += keep(*cell) ? 1u : 0u;
        return count;
    }
    std::size_t bytes_allocated() const { return m_bytes; }
    std::size_t collections() const { return m_account.collections; }
    std::uint32_t current_mark() const { return m_mark; } // what the last collection marked the cells it reached with
    // A cell grew after it was made — an array pushed to, an object given a
    // property, a scope a binding, a rope read flat, a buffer resized — and
    // says so here, by the bytes its size_in_bytes() now counts more. What
    // the estimate is between collections is the cells as adopted plus what
    // they have told it since; a collection asks every live cell again.
    void grew(std::size_t bytes) { m_bytes += bytes; }
    // Counts bytes held outside the heap against its ceiling.
    HeldOutside hold_outside(std::size_t bytes) { return { m_outside, bytes }; }
    // All that counts against the ceiling: the cells, what is held outside
    // them, and what the root providers last said they hold.
    std::size_t bytes_counted() const
    {
        // (A Persistent is a few hundred bytes with the host's record of it.)
        return m_bytes + m_outside->load(std::memory_order_relaxed) + m_provided + m_persistents.size() * 256;
    }
    // Whether `bytes` more in one piece could ever be let by.
    bool could_hold(std::size_t bytes) const { return m_limit == 0 || bytes <= m_limit; }

    // What was put off and what was asked for after all, counted for the
    // life of the heap: natives defined as descriptions and how many of
    // them something made into functions; natives made at once (from
    // closures, or by a definer that wanted the function); script functions
    // made, and how many were ever asked for their `prototype` object or
    // for their `length` or `name`. The measure of whether making things at
    // first use pays — and, read at a realm's birth, of what is still made
    // up front. SASHFOLD_LAZY_CENSUS=1 prints it when an engine ends, with
    // the names of the natives made at once.
    struct LazyCensus {
        std::uint64_t natives_described = 0;
        std::uint64_t natives_made_later = 0;
        std::uint64_t natives_made_at_once = 0;
        // Values a host makes on demand (an interface's object on the
        // global), and how many of them something looked at.
        std::uint64_t values_described = 0;
        std::uint64_t values_made = 0;
        // Groups of interfaces a host left until something touched what
        // they provide, and how many of them something did.
        std::uint64_t groups_described = 0;
        std::uint64_t groups_run = 0;
        std::uint64_t script_functions = 0;
        std::uint64_t prototypes_asked = 0;
        std::uint64_t names_or_lengths_asked = 0;
        // By name, the natives made at once; kept only under the census.
        std::unordered_map<std::string, std::uint32_t> at_once_names;
    };
    LazyCensus& lazy_census() { return m_lazy_census; }
    LazyCensus const& lazy_census() const { return m_lazy_census; }
    // Whether the census was asked for (the names are kept, and an engine
    // prints its figures as it ends).
    static bool lazy_census_asked();

    // What the collector has cost, for the host's account of a page: the
    // collections run, what they took all together on the steady clock and
    // the longest of them, and what the last one found live. Measured,
    // never acted on: when a collection is due stays a matter of counts.
    struct Account {
        std::size_t collections = 0;
        double collect_ms = 0;
        double longest_collect_ms = 0;
        std::size_t live_cells = 0; // after the last collection
        std::size_t live_bytes = 0;
    };
    Account const& account() const { return m_account; }
    // One collection as it ended, for a host that traces them: its number
    // (the first is 1), what it took, what it kept, what it swept (its
    // bytes by the estimate the cells had given), and the estimate the
    // next one is due past.
    struct Collection {
        std::size_t number;
        double ms;
        std::size_t live_cells;
        std::size_t live_bytes;
        std::size_t swept_cells;
        std::size_t swept_bytes;
        std::size_t threshold;
        // What it swept and what it kept by kind of cell, the kinds with
        // the most bytes first, each with its cells and the bytes they
        // said they were as they went: what a heap that collects without
        // end is filling with. Tallied for a traced collection alone.
        struct Kind {
            std::string name;
            std::size_t cells;
            std::size_t bytes;
        };
        std::vector<Kind> swept_kinds;
        std::vector<Kind> live_kinds;
    };
    // Told of every collection as it ends, once the heap is whole again.
    // It must not allocate on this heap.
    void set_on_collect(std::function<void(Collection const&)> hook) { m_on_collect = std::move(hook); }

    // A ceiling on what the heap may hold, in bytes; 0 is none. What is
    // LIVE after a collection is what counts — garbage is not the page's
    // fault — and a heap found over its ceiling says so from then on: the
    // interpreter ends whatever script is running and runs no other, which
    // is how a page that allocates without end stops at its own heap and
    // not at the machine's memory. With a ceiling set, a collection is due
    // by the time the estimate passes it, however large the live set is.
    void set_limit(std::size_t bytes) { m_limit = bytes; }
    std::size_t limit() const { return m_limit; }
    bool over_limit() const { return m_over_limit; }
    // The interpreter's step budget (it looks at the heap when the budget
    // is spent): spent at once when the heap is found over its ceiling, so
    // the running script stops at its next loop back-edge or call rather
    // than at its next scheduled look.
    void set_budget(std::int32_t* budget) { m_budget = budget; }
    // The longest string a script of this heap can make (js::max_string_length
    // unless told otherwise — a test tells it a thousand, and need not make
    // a gigabyte of string to see the RangeError).
    void set_max_string_length(std::size_t code_units) { m_max_string_length = code_units; }
    std::size_t max_string_length() const { return m_max_string_length; }

    // Growth that allocates nothing — numbers pushed onto one array in a
    // loop — reaches the estimate through grew() but brings no collection,
    // since none runs without an allocation (values may be held unrooted
    // across a step). The interpreter calls this as it steps, and the host
    // when a run of script has ended (a callback returned, a script
    // finished), and what the heap can say is only this: an estimate past
    // TWICE the ceiling is no garbage a collection was about to free —
    // collections come due at the ceiling — and the heap is over it.
    void poll_growth();
    void note_entry() { poll_growth(); }

    // No collection runs while one of these is alive; nests.
    class NoCollect {
    public:
        explicit NoCollect(Heap& heap)
            : m_heap(heap)
        {
            ++m_heap.m_no_collect;
        }
        ~NoCollect() { --m_heap.m_no_collect; }
        NoCollect(NoCollect const&) = delete;
        NoCollect& operator=(NoCollect const&) = delete;

    private:
        Heap& m_heap;
    };

private:
    friend class Persistent;
    friend class Shape;
    class Constructing {
    public:
        explicit Constructing(Heap& heap)
            : m_outer(s_constructing)
        {
            s_constructing = &heap;
        }
        ~Constructing() { s_constructing = m_outer; }
        Constructing(Constructing const&) = delete;
        Constructing& operator=(Constructing const&) = delete;

    private:
        Heap* m_outer;
    };
    static inline thread_local Heap* s_constructing = nullptr;
    // (Before everything that owns cells: it is the last to go.)
    CellPool m_pool;
    // The atom for contents whose hash() is `hash`: the recent atoms first,
    // then the table under its lock.
    JsString* atom_hashed(std::u16string_view, std::size_t hash);
    PropertyKey key_first_time(JsString*);
    JsString* intern(std::u16string_view);
    void adopt(std::unique_ptr<Cell>, bool lazily);
    void maybe_collect();
    void intern_well_known();

    // The shapes the objects with no prototype start from, by flags (the
    // other roots are kept by their prototypes), and the cells holding
    // others weakly.
    std::vector<std::pair<std::uint8_t, Shape*>> m_null_roots;
    std::vector<Cell*> m_weak_holders;
    std::uint32_t m_prototype_epoch = 0;
    static std::size_t key_bit(PropertyKey const& key)
    {
        return static_cast<std::size_t>((static_cast<std::uint64_t>(key.hash()) * 0x9e3779b97f4a7c15ull) >> 52) & 4095;
    }
    std::array<std::uint64_t, 64> m_cached_keys {};

    // The cells: the kinds swept lazily (sweeps_lazily), then every other.
    std::vector<std::unique_ptr<Cell>> m_cells;
    std::vector<std::unique_ptr<Cell>> m_prompt_cells;
    std::vector<Cell*> m_mark_stack; // the collector's worklist, its room kept between collections
    std::uint32_t m_mark = Tracer::standalone_mark; // advanced before each collection; never the standalone mark again
    bool m_exact_next = false; // the last estimate could not be trusted: the next collection measures every live cell
    void collect(bool everything);
    std::size_t m_old_cells = 0; // how many of m_cells, from its start, were there at the last collection's end
    // Keys view the atom's own data; cells never move, so the views hold.
    std::unordered_map<std::u16string_view, JsString*> m_atoms;
    // Held by every reader and writer of the table above: a parse on
    // another thread interns while the page runs and collects.
    mutable std::mutex m_atoms_mutex;
    std::vector<std::unique_ptr<JsString>> m_foreign_atoms; // made by atom_from_any_thread
    // The atoms the heap's own thread found or made lately, one per spot of
    // their hash: a name asked for again — a key built anew each time, a
    // number's name — is found with no lock. Only that thread reads or
    // writes it; atoms are never collected, so an entry never dangles.
    static constexpr std::size_t recent_atom_spots = 4096;
    std::array<JsString*, recent_atom_spots> m_recent_atoms {};
    std::array<JsString*, 128> m_unit_strings {}; // unit_string()'s, by code unit
    std::vector<RootProvider*> m_root_providers;
    std::unordered_set<Persistent*> m_persistents;
    WellKnownAtoms m_well_known;
    std::size_t m_bytes = 0; // estimated live + garbage since the last collection
    std::shared_ptr<std::atomic<std::size_t>> m_outside = std::make_shared<std::atomic<std::size_t>>(0);
    std::size_t m_provided = 0; // the providers' bytes_held() at the last collection under a ceiling
    std::size_t m_threshold = 8u * 1024u * 1024u;
    std::size_t m_counted_after = 0; // what was counted when the last collection ended
    std::chrono::steady_clock::time_point m_collected_at = std::chrono::steady_clock::now(); // when it ended
    Account m_account;
    LazyCensus m_lazy_census;
    std::function<void(Collection const&)> m_on_collect;
    std::size_t m_max_string_length = js::max_string_length;
    std::size_t m_limit = 0; // the ceiling; 0 is none
    bool m_over_limit = false; // what was live after a collection passed it
    std::int32_t* m_budget = nullptr;
    void passed_limit()
    {
        m_over_limit = true;
        if (m_budget != nullptr)
            *m_budget = 0;
    }
    int m_no_collect = 0;
    bool m_stress = false;
    bool m_collecting = false;
};

// A value kept alive from outside the heap for as long as the handle
// exists: a timer's callback, a listener the shell holds, a wrapper the
// bindings hand to C++ code.
class Persistent {
public:
    explicit Persistent(Heap& heap, Value value = {});
    ~Persistent();
    Persistent(Persistent&&) noexcept;
    Persistent& operator=(Persistent&&) noexcept;
    Persistent(Persistent const&) = delete;
    Persistent& operator=(Persistent const&) = delete;

    Value const& value() const { return m_value; }
    void set(Value value) { m_value = value; }
    Heap& heap() const { return *m_heap; }

private:
    friend class Heap;
    Heap* m_heap;
    Value m_value;
};

inline std::optional<PropertyKey> Heap::known_key(JsString* name) const
{
    if (!name->m_index_known)
        return std::nullopt;
    if (name->m_is_index)
        return PropertyKey::index(name->m_index);
    if (name->m_atom)
        return PropertyKey::atom(name);
    if (name->m_atom_of != nullptr && name->m_heap == this)
        return PropertyKey::atom(name->m_atom_of);
    return std::nullopt;
}

inline PropertyKey Heap::key(JsString* name)
{
    // What a string has learned once it was a key: whether it is an index,
    // and its atom (itself, when it is one).
    if (name->m_index_known) [[likely]] {
        if (name->m_is_index)
            return PropertyKey::index(name->m_index);
        if (name->m_atom)
            return PropertyKey::atom(name);
        if (name->m_atom_of != nullptr && name->m_heap == this)
            return PropertyKey::atom(name->m_atom_of);
    }
    return key_first_time(name);
}

inline bool Cell::marked() const
{
    return m_heap != nullptr && m_mark == m_heap->current_mark();
}

}
