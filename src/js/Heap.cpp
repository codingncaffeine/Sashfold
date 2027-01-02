#include "js/Heap.h"

#include "js/Object.h"
#include "js/Shape.h"
#include "js/Strings.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <typeinfo>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(__linux__) || defined(__APPLE__)
#include <sys/mman.h>
#endif
#if __has_include(<cxxabi.h>)
#include <cxxabi.h>
#endif

namespace sashfold::js {

// ---------------------------------------------------------------- Tracer

void Tracer::drain()
{
    // Marking at the visit and tracing here keeps the walk iterative: a
    // scope chain a script nests ten thousand deep costs worklist
    // entries, never stack frames.
    for (;;) {
        while (!m_worklist.empty()) {
            Cell* const cell = m_worklist.back();
            m_worklist.pop_back();
            cell->trace(*this);
        }
        bool waited = false;
        for (Cell*& waiting : m_ring) {
            if (waiting == nullptr)
                continue;
            Cell* const cell = waiting;
            waiting = nullptr;
            waited = true;
            reach(cell);
        }
        if (!waited && m_worklist.empty())
            return;
    }
}

// -------------------------------------------------------------- JsString

void JsString::trace(Tracer& tracer)
{
    tracer.visit(static_cast<Cell*>(m_left));
    tracer.visit(static_cast<Cell*>(m_right));
}

void JsString::flatten() const
{
    // The halves in order, each a flat run of code units or a rope of its
    // own. A string appended to a hundred thousand times is a tree that
    // deep down its left side, so the walk keeps its own stack: recursion
    // would cost the machine's for what a vector holds. A half already
    // read is flat by then and copied as one run.
    std::u16string whole;
    whole.reserve(m_length);
    std::vector<JsString const*> pending;
    pending.push_back(this);
    while (!pending.empty()) {
        JsString const* const node = pending.back();
        pending.pop_back();
        if (node->m_left == nullptr) {
            whole += node->m_data;
            continue;
        }
        pending.push_back(node->m_right);
        pending.push_back(node->m_left);
    }
    m_data = std::move(whole);
    m_left = nullptr;
    m_right = nullptr;
    // The flat copy is new memory; the halves stay what they were until
    // nothing else keeps them.
    if (Heap* owner = heap())
        owner->grew(m_length * 2);
}

std::string JsString::to_utf8() const
{
    return utf8_from_utf16(flat());
}

std::optional<std::uint32_t> JsString::as_array_index() const
{
    if (!m_index_known) {
        auto const index = array_index_of(flat());
        m_is_index = index.has_value();
        m_index = index.value_or(0);
        m_index_known = true;
    }
    if (m_is_index)
        return m_index;
    return std::nullopt;
}

std::size_t JsString::hash_of(std::u16string_view units)
{
    // FNV-1a over the code units: it needs no table, and a property map's
    // buckets do not care about cryptographic strength.
    std::uint64_t h = 14695981039346656037ull;
    for (char16_t const unit : units) {
        h ^= static_cast<std::uint64_t>(unit);
        h *= 1099511628211ull;
    }
    return static_cast<std::size_t>(h);
}

std::size_t JsString::hash() const
{
    if (!m_hash_known) {
        m_hash = hash_of(flat());
        m_hash_known = true;
    }
    return m_hash;
}

// ------------------------------------------------------------------ Heap

Heap::Heap()
{
    intern_well_known();
    // SASHFOLD_GC_STRESS=1 collects at every allocation, so a value
    // left unrooted across an allocation dies at once instead of now
    // and then (the instrument for a crash a run shows only sometimes).
    static bool const stress = [] {
        char const* const value = std::getenv("SASHFOLD_GC_STRESS");
        return value != nullptr && value[0] == '1';
    }();
    m_stress = stress;
}

bool Heap::lazy_census_asked()
{
    static bool const asked = [] {
        char const* const value = std::getenv("SASHFOLD_LAZY_CENSUS");
        return value != nullptr && value[0] == '1';
    }();
    return asked;
}

namespace {

// Storage that begins at a multiple of `alignment`.
void* aligned_storage(std::size_t alignment, std::size_t bytes)
{
#if defined(_WIN32)
    void* const storage = _aligned_malloc(bytes, alignment);
#else
    void* const storage = std::aligned_alloc(alignment, bytes);
#endif
    if (storage == nullptr)
        std::abort();
    return storage;
}

void release_aligned(void* storage)
{
#if defined(_WIN32)
    _aligned_free(storage);
#else
    std::free(storage);
#endif
}

// The process's store of chunks: memory taken from the system in slabs of
// thirty-two, the chunks no pool is using kept for the next that asks. A
// chunk that comes back is told to the system as memory it may take (its
// address stays ours), so a page that made a great many objects and let
// them go does not hold their memory for good.
class ChunkStore {
public:
    void* take()
    {
        std::lock_guard<std::mutex> const guard(m_lock);
        if (m_free.empty()) {
            constexpr std::size_t slab = 32;
            auto* const storage = static_cast<char*>(aligned_storage(CellPool::chunk_size, slab * CellPool::chunk_size));
            for (std::size_t i = slab; i-- > 0;)
                m_free.push_back(storage + i * CellPool::chunk_size);
        }
        void* const chunk = m_free.back();
        m_free.pop_back();
        return chunk;
    }
    void give(void* chunk)
    {
#if defined(__linux__) || defined(__APPLE__)
        ::madvise(chunk, CellPool::chunk_size, MADV_DONTNEED);
#endif
        std::lock_guard<std::mutex> const guard(m_lock);
        m_free.push_back(chunk);
    }

private:
    std::mutex m_lock;
    std::vector<void*> m_free;
};

// Never taken down: a cell may be dropped as the process ends.
ChunkStore& chunk_store()
{
    static ChunkStore* const store = new ChunkStore;
    return *store;
}

// The pool of cells no heap is making, and its lock.
std::mutex& shared_pool_lock()
{
    static std::mutex* const lock = new std::mutex;
    return *lock;
}

}

CellPool::~CellPool()
{
    // Every cell of it has gone: each chunk is the class's current one,
    // in a list of chunks with room, in the list of empty ones, or full
    // and in none. The last kind cannot be: a full chunk has cells.
    ChunkStore& store = chunk_store();
    for (std::size_t size_class = 0; size_class < classes; ++size_class) {
        if (m_current[size_class] != nullptr)
            store.give(m_current[size_class]);
        for (Chunk* chunk = m_with_room[size_class]; chunk != nullptr;) {
            Chunk* const next = chunk->next;
            store.give(chunk);
            chunk = next;
        }
    }
    for (Chunk* chunk = m_empty; chunk != nullptr;) {
        Chunk* const next = chunk->next;
        store.give(chunk);
        chunk = next;
    }
}

void* CellPool::take_from_another(std::size_t size_class)
{
    // The class's chunk is full (it is in no list until one of its blocks
    // comes back) or there is none yet: on to another of its chunks that
    // has room, then to one nothing is using, then to a new one.
    if (Chunk* const full = m_current[size_class]; full != nullptr)
        full->listed = false;
    Chunk* chunk = m_with_room[size_class];
    if (chunk != nullptr) {
        m_with_room[size_class] = chunk->next;
        if (chunk->next != nullptr)
            chunk->next->previous = nullptr;
    } else {
        char* storage = nullptr;
        if (m_empty != nullptr) {
            storage = reinterpret_cast<char*>(m_empty);
            m_empty = m_empty->next;
            --m_empty_count;
        } else {
            storage = static_cast<char*>(chunk_store().take());
            ++m_chunk_count;
        }
        chunk = new (storage) Chunk { this, nullptr, nullptr, nullptr, storage + header, nullptr, static_cast<std::uint32_t>(size_class), 0, false };
        // (As many whole blocks as fit.)
        std::size_t const size = size_of_class(size_class);
        chunk->end = chunk->unused + (chunk_size - header) / size * size;
    }
    chunk->next = nullptr;
    chunk->previous = nullptr;
    chunk->listed = false;
    m_current[size_class] = chunk;
    ++chunk->live;
    if (Free* const block = chunk->free; block != nullptr) {
        chunk->free = block->next;
        return block;
    }
    void* const block = chunk->unused;
    chunk->unused += size_of_class(size_class);
    return block;
}

void* CellPool::take_large(std::size_t bytes)
{
    std::size_t const whole = (bytes + header + chunk_size - 1) & ~(chunk_size - 1);
    auto* const storage = static_cast<char*>(aligned_storage(chunk_size, whole));
    new (storage) Chunk { nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, 0, 1, false };
    return storage + header;
}

void* CellPool::take_shared(std::size_t bytes)
{
    static CellPool* const shared = [] {
        auto* const pool = new CellPool;
        pool->m_shared = true;
        return pool;
    }();
    std::lock_guard<std::mutex> const guard(shared_pool_lock());
    return shared->take(bytes);
}

void CellPool::give_to(Chunk& chunk, void* block) noexcept
{
    auto* const freed = static_cast<Free*>(block);
    freed->next = chunk.free;
    chunk.free = freed;
    --chunk.live;
    std::size_t const size_class = chunk.size_class;
    if (&chunk == m_current[size_class])
        return;
    if (chunk.live != 0) {
        // It has room now: where its class looks next.
        if (!chunk.listed) {
            chunk.previous = nullptr;
            chunk.next = m_with_room[size_class];
            if (chunk.next != nullptr)
                chunk.next->previous = &chunk;
            m_with_room[size_class] = &chunk;
            chunk.listed = true;
        }
        return;
    }
    // Nothing of it in use: out of its class's list, and kept for
    // whichever class wants a chunk next, or given back.
    if (chunk.listed) {
        if (chunk.previous != nullptr)
            chunk.previous->next = chunk.next;
        else
            m_with_room[size_class] = chunk.next;
        if (chunk.next != nullptr)
            chunk.next->previous = chunk.previous;
        chunk.listed = false;
    }
    if (m_empty_count < kept_empty) {
        chunk.next = m_empty;
        m_empty = &chunk;
        ++m_empty_count;
        return;
    }
    --m_chunk_count;
    chunk_store().give(&chunk);
}

void CellPool::give(void* block) noexcept
{
    auto* const chunk = reinterpret_cast<Chunk*>(reinterpret_cast<std::uintptr_t>(block) & ~static_cast<std::uintptr_t>(chunk_size - 1));
    CellPool* const pool = chunk->pool;
    if (pool == nullptr) {
        release_aligned(chunk);
        return;
    }
    if (pool->m_shared) {
        std::lock_guard<std::mutex> const guard(shared_pool_lock());
        pool->give_to(*chunk, block);
        return;
    }
    pool->give_to(*chunk, block);
}

// Under the address sanitizer a cell's storage is the general allocator's,
// so that a cell used after it was dropped is still reported.
#if defined(__SANITIZE_ADDRESS__)
#define SASHFOLD_PLAIN_CELLS 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SASHFOLD_PLAIN_CELLS 1
#endif
#endif

void* Cell::operator new(std::size_t size)
{
#if defined(SASHFOLD_PLAIN_CELLS)
    return ::operator new(size);
#else
    Heap* const heap = Heap::constructing();
    return heap != nullptr ? heap->pool().take(size) : CellPool::take_shared(size);
#endif
}

void* Cell::operator new(std::size_t size, Extra extra)
{
    return operator new(size + extra.bytes);
}

void Cell::operator delete(void* block) noexcept
{
#if defined(SASHFOLD_PLAIN_CELLS)
    ::operator delete(block);
#else
    if (block != nullptr)
        CellPool::give(block);
#endif
}

Heap::~Heap()
{
    // A Persistent that outlives its heap must not touch the dead
    // registry from its destructor; it is told the heap is gone.
    for (Persistent* persistent : m_persistents)
        persistent->m_heap = nullptr;
    m_persistents.clear();
    // The atom table views the cells' data; drop it before the cells go.
    m_atoms.clear();
    m_weak_holders.clear();
    m_null_roots.clear();
    m_prompt_cells.clear();
    m_cells.clear();
}

void Heap::adopt(std::unique_ptr<Cell> cell, bool lazily)
{
    cell->m_heap = this;
    m_bytes += cell->size_in_bytes();
    (lazily ? m_cells : m_prompt_cells).push_back(std::move(cell));
}

namespace {

double ms_since(std::chrono::steady_clock::time_point const started)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
}

// A cell's class as a reader would name it, for a traced collection: the
// runtime's mangled name made readable where the runtime can, with the
// namespaces that every cell shares left off.
std::string kind_name(char const* mangled)
{
    std::string name = mangled;
#if __has_include(<cxxabi.h>)
    int status = 0;
    if (char* const readable = abi::__cxa_demangle(mangled, nullptr, nullptr, &status); readable != nullptr) {
        if (status == 0)
            name = readable;
        std::free(readable);
    }
#endif
    for (std::size_t at = name.find("sashfold::"); at != std::string::npos; at = name.find("sashfold::", at))
        name.erase(at, 10);
    return name;
}

// The tally of a traced collection by kind, the kinds with the most
// bytes first, the eight biggest.
struct KindTally {
    std::size_t cells = 0;
    std::size_t bytes = 0;
};

std::vector<Heap::Collection::Kind> biggest_kinds(std::unordered_map<char const*, KindTally> const& tally)
{
    std::vector<Heap::Collection::Kind> kinds;
    for (auto const& [mangled, counts] : tally)
        kinds.push_back(Heap::Collection::Kind { kind_name(mangled), counts.cells, counts.bytes });
    std::sort(kinds.begin(), kinds.end(), [](Heap::Collection::Kind const& a, Heap::Collection::Kind const& b) { return a.bytes > b.bytes; });
    if (kinds.size() > 8)
        kinds.resize(8);
    return kinds;
}

}

void Heap::poll_growth()
{
    if (m_collecting)
        return;
    if (m_limit != 0 && bytes_counted() / 2 > m_limit)
        passed_limit();
}

bool Heap::collect_if_grown()
{
    if (m_no_collect > 0 || m_collecting)
        return false;
    // (By a quarter and two megabytes at least: less is not worth the marking.)
    std::size_t const counted = bytes_counted();
    if (counted < m_counted_after + std::max<std::size_t>(2u * 1024u * 1024u, m_counted_after / 4))
        return false;
    collect(false);
    return true;
}

bool Heap::has_grown() const
{
    std::size_t const counted = bytes_counted();
    return counted >= m_counted_after + std::max<std::size_t>(2u * 1024u * 1024u, m_counted_after / 4);
}

void Heap::maybe_collect()
{
    if (m_no_collect > 0 || m_collecting)
        return;
    if (m_stress || bytes_counted() > m_threshold)
        collect(m_stress);
}

void Heap::collect(bool everything)
{
    // An explicit collect() honours the same guards as the automatic one:
    // a native that took a NoCollect scope is holding unrooted cells, and
    // a cell's trace() must never re-enter the collector.
    if (m_no_collect > 0 || m_collecting)
        return;
    m_collecting = true;
    auto const started = std::chrono::steady_clock::now();
    std::size_t const cells_before = cell_count();
    std::size_t const bytes_before = m_bytes;

    // This collection's mark: a fresh number, so no cell need be cleared
    // first — every cell still carries the mark of the last collection that
    // reached it, or none, and neither is this one's.
    if (++m_mark == Tracer::standalone_mark)
        ++m_mark;

    // Roots: the atom table (atoms are permanent, so marking them is how
    // they survive rather than a special case in the sweep), the
    // well-known symbols, every RootProvider and every Persistent. The
    // tracer's worklist is the heap's, kept between collections: grown
    // from nothing each time it cost a dozen copies of itself.
    Tracer tracer(m_mark);
    tracer.m_worklist.swap(m_mark_stack);
    {
        std::lock_guard<std::mutex> const lock(m_atoms_mutex);
        for (auto const& entry : m_atoms)
            tracer.visit(entry.second);
    }
    tracer.visit(m_well_known.symbol_to_primitive);
    tracer.visit(m_well_known.symbol_to_string_tag);
    tracer.visit(m_well_known.symbol_iterator);
    tracer.visit(m_well_known.symbol_has_instance);
    tracer.visit(m_well_known.symbol_is_concat_spreadable);
    tracer.visit(m_well_known.symbol_match);
    tracer.visit(m_well_known.symbol_match_all);
    tracer.visit(m_well_known.symbol_replace);
    tracer.visit(m_well_known.symbol_search);
    tracer.visit(m_well_known.symbol_split);
    tracer.visit(m_well_known.symbol_species);
    tracer.visit(m_well_known.symbol_unscopables);
    tracer.visit(m_well_known.symbol_async_iterator);
    tracer.visit(m_well_known.symbol_dispose);
    tracer.visit(m_well_known.symbol_async_dispose);
    for (RootProvider* provider : m_root_providers)
        provider->trace_roots(tracer);
    for (Persistent const* persistent : m_persistents)
        tracer.visit(persistent->m_value);
    for (auto const& [flags, root] : m_null_roots)
        tracer.visit(root);

    // Drain: visit() marked and queued; trace() shows the tracer what
    // each cell keeps alive. Nothing recurses.
    tracer.drain();
    tracer.m_worklist.swap(m_mark_stack); // empty now, its room kept

    // What is held weakly: each holder that stays lets go of what did not
    // (a shape of the shapes made from it), before anything is freed.
    std::erase_if(m_weak_holders, [&](Cell* holder) {
        if (holder->m_mark != m_mark)
            return true;
        holder->clear_weak();
        return false;
    });
    for (RootProvider* provider : m_root_providers)
        provider->clear_weak_roots();

    // What stays is measured exactly — every live cell asked its size —
    // at every eighth collection, at one that traces (the tally by kind
    // wants it), and at any that could find the heap over its ceiling,
    // where the verdict must not rest on an estimate. The others learn
    // what went from the cells they free and keep the estimate as it
    // stood less that: a cell tells the heap of its growth as it grows,
    // so the estimate is the adoptions and the growth, and asking half a
    // million live cells again at every collection was the sweep's cost.
    bool const tracing = static_cast<bool>(m_on_collect);
    bool const exact = everything || tracing || m_exact_next || m_account.collections % 8 == 0 || (m_limit != 0 && bytes_counted() >= m_limit);
    std::unordered_map<char const*, KindTally> swept_by_kind;
    std::unordered_map<char const*, KindTally> live_by_kind;
    std::size_t live = 0;
    std::size_t swept = 0;
    // The sweep. Of the kinds swept lazily: every cell at an exact
    // collection, otherwise the cells made since the last one (those
    // before them stay as they are, the unreachable among them too, until
    // a collection that looks at all). Of every other kind: every cell,
    // always. Each cell is asked for a few cells ahead of where the sweep
    // looks, as the tracer asks for its cells.
    auto const sweep = [&](std::vector<std::unique_ptr<Cell>>& cells, std::size_t from) {
        std::size_t const count = cells.size();
        std::size_t kept = std::min(from, count);
        for (std::size_t i = kept; i < count; ++i) {
#if defined(__GNUC__)
            if (i + 12 < count)
                __builtin_prefetch(cells[i + 12].get());
#endif
            std::unique_ptr<Cell>& owned = cells[i];
            Cell const& cell = *owned;
            if (cell.m_mark == m_mark) {
                if (exact) {
                    std::size_t const bytes = cell.size_in_bytes();
                    live += bytes;
                    if (tracing) {
                        KindTally& kind = live_by_kind[typeid(cell).name()];
                        ++kind.cells;
                        kind.bytes += bytes;
                    }
                }
                if (kept != i)
                    cells[kept] = std::move(owned);
                ++kept;
                continue;
            }
            std::size_t const bytes = cell.size_in_bytes();
            swept += bytes;
            if (tracing) {
                KindTally& kind = swept_by_kind[typeid(cell).name()];
                ++kind.cells;
                kind.bytes += bytes;
            }
            owned.reset();
        }
        cells.resize(kept);
    };
    sweep(m_cells, exact ? 0 : m_old_cells);
    m_old_cells = m_cells.size();
    sweep(m_prompt_cells, 0);
    if (!exact) {
        // The estimate less what went. A growth the heap was never told of
        // could leave less than went; then the next collection measures.
        m_exact_next = swept > bytes_before;
        live = swept > bytes_before ? 0 : bytes_before - swept;
    } else {
        m_exact_next = false;
    }

    // The next collection is due once the heap has grown by a factor over
    // what lives, never sooner than the floor: a small heap should not
    // collect on every few kilobytes, and a heap that is growing — a page
    // loading — should not be marked at every doubling. Every collection
    // costs the live set to mark, so the factor decides how many times a
    // page is marked on its way up: at three times, a heap growing to a
    // hundred megabytes is marked at eight, twenty-four and seventy-two.
    // The factor goes by how fast the page allocates, as the other engines
    // set theirs. Collections that come within a second of each other are a
    // page in the middle of work, which is given room: three times what
    // lives, less as the heap grows past a hundred megabytes, down to one
    // and a half at five hundred. A page that allocates slowly is collected
    // at one and a half times what lives: its garbage would otherwise stand
    // at twice its live set for as long as the tab is open.
    std::size_t const floor = 8u * 1024u * 1024u;
    bool const in_a_burst = std::chrono::duration<double, std::milli>(started - m_collected_at).count() < 1000.0;
    m_bytes = live; // every cell that stayed was just asked
    // What is held outside the cells is held all the same: it counts in when
    // the next collection is due, and against the ceiling.
    if (m_limit != 0) {
        m_provided = 0;
        for (RootProvider* provider : m_root_providers)
            m_provided += provider->bytes_held();
    }
    std::size_t const counted = bytes_counted();
    double factor = 1.5;
    if (in_a_burst) {
        double const megabytes = static_cast<double>(counted) / (1024.0 * 1024.0);
        factor = megabytes <= 100.0 ? 3.0 : megabytes >= 500.0 ? 1.5 : 3.0 - 1.5 * (megabytes - 100.0) / 400.0;
    }
    m_threshold = std::max<std::size_t>(floor, static_cast<std::size_t>(static_cast<double>(counted) * factor));
    m_counted_after = counted;
    // Under a ceiling the heap may not double past it unlooked at: the
    // next collection is due at the ceiling at the latest (and a floor's
    // worth on, for a live set that already stands at it).
    if (m_limit != 0) {
        m_threshold = std::min(m_threshold, std::max(m_limit, counted + floor));
        m_over_limit = false;
        if (counted > m_limit) {
            // (The verdict rests on a measure: with an estimate, the next
            // allocation collects again and measures.)
            if (exact) {
                passed_limit();
            } else {
                m_exact_next = true;
                m_threshold = 0;
            }
        }
    }
    double const ms = ms_since(started);
    m_collected_at = std::chrono::steady_clock::now();
    ++m_account.collections;
    m_account.collect_ms += ms;
    m_account.longest_collect_ms = std::max(m_account.longest_collect_ms, ms);
    m_account.live_cells = cell_count();
    m_account.live_bytes = live;
    m_collecting = false;
    if (tracing) {
        m_on_collect(Collection { m_account.collections, ms, cell_count(), live, cells_before - cell_count(), swept,
            m_threshold, biggest_kinds(swept_by_kind), biggest_kinds(live_by_kind) });
    }
}

Object* Heap::allocate_object(Object* prototype, std::uint32_t slots)
{
    maybe_collect();
    Constructing const constructing(*this);
    std::uint32_t const room = Object::inline_room_for(slots);
    std::unique_ptr<Object> cell(new (Cell::Extra { (room - Object::inline_slot_capacity) * sizeof(Value) }) Object(prototype, Object::Room { room }));
    Object* const raw = cell.get();
    adopt(std::move(cell), true);
    return raw;
}

JsString* Heap::string(std::u16string data)
{
    return allocate<JsString>(std::move(data));
}

JsString* Heap::string(std::string_view utf8)
{
    return string(utf16_from_utf8(utf8));
}

JsString* Heap::string(char16_t code_unit)
{
    return string(std::u16string(1, code_unit));
}

JsString* Heap::unit_string(char16_t code_unit)
{
    if (code_unit < m_unit_strings.size()) {
        JsString*& unit = m_unit_strings[code_unit];
        if (unit == nullptr)
            unit = atom(std::u16string_view(&code_unit, 1));
        return unit;
    }
    return string(code_unit);
}

JsString* Heap::concat(JsString* left, JsString* right)
{
    if (left->is_empty())
        return right;
    if (right->is_empty())
        return left;
    // Below this a copy is cheaper than a cell over the two; the engines
    // draw the line near here (V8 at 13).
    constexpr std::size_t rope_min_length = 32;
    std::size_t const length = left->length() + right->length();
    if (length < rope_min_length) {
        std::u16string joined;
        joined.reserve(length);
        joined += left->view();
        joined += right->view();
        return allocate<JsString>(std::move(joined));
    }
    return allocate<JsString>(left, right);
}

JsString* Heap::atom(std::u16string_view contents)
{
    return atom_hashed(contents, JsString::hash_of(contents));
}

JsString* Heap::atom_hashed(std::u16string_view contents, std::size_t hash)
{
    // The spot by the hash's top bits (Fibonacci hashing spreads the low
    // ones, which FNV leaves poorly mixed for short names).
    std::size_t const spot = static_cast<std::size_t>((static_cast<std::uint64_t>(hash) * 0x9e3779b97f4a7c15ull) >> 52) & (recent_atom_spots - 1);
    JsString*& recent = m_recent_atoms[spot];
    if (recent != nullptr && recent->equals(contents))
        return recent;
    JsString* const found = intern(contents);
    recent = found;
    return found;
}

JsString* Heap::intern(std::u16string_view contents)
{
    {
        std::lock_guard<std::mutex> const lock(m_atoms_mutex);
        auto const found = m_atoms.find(contents);
        if (found != m_atoms.end())
            return found->second;
    }
    // Naming a property is never where a collection runs: a name is asked
    // for beside the value it is about to hold — put(key("url"), string(…)),
    // the string made first by either compiler — and a collection here swept
    // that value before it had a holder. (glibc then gave the name the
    // string's own block, so the property silently held its own name; an
    // allocator that picks another block left it dangling.) What this cell
    // adds is collected for at the next allocation that is not a name.
    std::u16string copy(contents);
    JsString* cell = nullptr;
    {
        NoCollect const naming(*this);
        cell = allocate<JsString>(std::move(copy));
    }
    std::lock_guard<std::mutex> const lock(m_atoms_mutex);
    // The key views the atom's own data; the cell never moves and the
    // data is immutable, so the view stays valid for the heap's life. A
    // parse on another thread may have made the atom meanwhile: its cell
    // stands, and this one is an ordinary string left to the collector.
    auto const [entry, made] = m_atoms.emplace(cell->view(), cell);
    if (!made)
        return entry->second;
    cell->m_atom = true;
    return cell;
}

JsString* Heap::atom_from_any_thread(std::u16string_view contents)
{
    std::lock_guard<std::mutex> const lock(m_atoms_mutex);
    auto const found = m_atoms.find(contents);
    if (found != m_atoms.end())
        return found->second;
    auto cell = std::make_unique<JsString>(std::u16string(contents));
    cell->m_atom = true;
    cell->m_heap = this;
    JsString* const made = cell.get();
    m_atoms.emplace(made->view(), made);
    m_foreign_atoms.push_back(std::move(cell));
    return made;
}

JsString* Heap::atom(std::string_view utf8)
{
    std::u16string const contents = utf16_from_utf8(utf8);
    return atom(std::u16string_view(contents));
}

JsString* Heap::atom(JsString* existing)
{
    if (existing->is_atom())
        return existing;
    if (existing->m_atom_of != nullptr && existing->m_heap == this)
        return existing->m_atom_of;
    JsString* const found = atom_hashed(existing->view(), existing->hash());
    // Only a string of this heap's keeps it: a cell no heap adopted (the
    // one-unit strings a String object's elements are, shared by every heap
    // of the thread) would keep an atom past its heap's end.
    if (existing->m_heap == this)
        existing->m_atom_of = found;
    return found;
}

PropertyKey Heap::key(std::u16string_view name)
{
    if (auto const index = array_index_of(name))
        return PropertyKey::index(*index);
    return PropertyKey::atom(atom(name));
}

PropertyKey Heap::key(std::string_view utf8)
{
    std::u16string const name = utf16_from_utf8(utf8);
    return key(std::u16string_view(name));
}

PropertyKey Heap::key_first_time(JsString* name)
{
    if (auto const index = name->as_array_index())
        return PropertyKey::index(*index);
    return PropertyKey::atom(atom(name));
}

PropertyKey Heap::key(double number)
{
    // An integral Number in 0 … 2^32 − 2 is an array index (§6.1.7);
    // ToString(-0) is "0", so −0 lands on index 0 rather than an atom.
    // NaN fails both comparisons and Infinity the upper one, so each
    // falls through to its Number::toString spelling.
    if (number >= 0 && number <= 4294967294.0 && std::floor(number) == number)
        return PropertyKey::index(static_cast<std::uint32_t>(number));
    std::u16string const name = number_to_string(number);
    return PropertyKey::atom(atom(std::u16string_view(name)));
}

PropertyKey Heap::key(std::uint32_t index)
{
    // 2^32 − 1 is not an array index (§6.1.7); it is the string name
    // "4294967295", which is how `length`-sized loops never alias it.
    if (index == 0xFFFFFFFFu)
        return PropertyKey::atom(atom(std::u16string_view(u"4294967295")));
    return PropertyKey::index(index);
}

JsString* Heap::key_to_string(PropertyKey const& property_key)
{
    switch (property_key.kind()) {
    case PropertyKey::Kind::Atom:
        return property_key.as_atom();
    case PropertyKey::Kind::Index:
        return atom(std::string_view(std::to_string(property_key.as_index())));
    case PropertyKey::Kind::Symbol:
        return nullptr;
    }
    return nullptr;
}

Symbol* Heap::symbol(JsString* description)
{
    // The description is the caller's and may be unrooted; a collection
    // in allocate() would sweep it out from under the new symbol.
    NoCollect const guard(*this);
    return allocate<Symbol>(description);
}

Symbol* Heap::private_symbol(JsString* description)
{
    NoCollect const guard(*this);
    return allocate<Symbol>(description, true);
}

void Heap::add_root_provider(RootProvider* provider)
{
    if (std::find(m_root_providers.begin(), m_root_providers.end(), provider) == m_root_providers.end())
        m_root_providers.push_back(provider);
}

void Heap::remove_root_provider(RootProvider* provider)
{
    std::erase(m_root_providers, provider);
}

void Heap::intern_well_known()
{
    WellKnownAtoms& a = m_well_known;
    a.empty = atom(std::string_view(""));
    a.length = atom(std::string_view("length"));
    a.prototype = atom(std::string_view("prototype"));
    a.constructor = atom(std::string_view("constructor"));
    a.name = atom(std::string_view("name"));
    a.message = atom(std::string_view("message"));
    a.cause = atom(std::string_view("cause"));
    a.stack = atom(std::string_view("stack"));
    a.value = atom(std::string_view("value"));
    a.get = atom(std::string_view("get"));
    a.set = atom(std::string_view("set"));
    a.writable = atom(std::string_view("writable"));
    a.enumerable = atom(std::string_view("enumerable"));
    a.configurable = atom(std::string_view("configurable"));
    a.to_string = atom(std::string_view("toString"));
    a.value_of = atom(std::string_view("valueOf"));
    a.to_json = atom(std::string_view("toJSON"));
    a.arguments = atom(std::string_view("arguments"));
    a.callee = atom(std::string_view("callee"));
    a.caller = atom(std::string_view("caller"));
    a.index = atom(std::string_view("index"));
    a.input = atom(std::string_view("input"));
    a.groups = atom(std::string_view("groups"));
    a.last_index = atom(std::string_view("lastIndex"));
    a.source = atom(std::string_view("source"));
    a.flags = atom(std::string_view("flags"));
    a.global = atom(std::string_view("global"));
    a.undefined = atom(std::string_view("undefined"));
    a.null = atom(std::string_view("null"));
    a.true_ = atom(std::string_view("true"));
    a.false_ = atom(std::string_view("false"));
    a.object = atom(std::string_view("object"));
    a.function = atom(std::string_view("function"));
    a.number = atom(std::string_view("number"));
    a.string = atom(std::string_view("string"));
    a.boolean = atom(std::string_view("boolean"));
    a.symbol = atom(std::string_view("symbol"));
    a.bigint = atom(std::string_view("bigint"));
    a.nan = atom(std::string_view("NaN"));
    a.infinity = atom(std::string_view("Infinity"));
    a.negative_infinity = atom(std::string_view("-Infinity"));
    a.zero = atom(std::string_view("0"));
    a.eval = atom(std::string_view("eval"));
    a.default_ = atom(std::string_view("default"));
    a.proto = atom(std::string_view("__proto__"));
    a.anonymous = atom(std::string_view("anonymous"));
    a.object_object = atom(std::string_view("[object Object]"));
    a.error = atom(std::string_view("Error"));
    a.done = atom(std::string_view("done"));
    a.next = atom(std::string_view("next"));
    a.description = atom(std::string_view("description"));
    a.raw = atom(std::string_view("raw"));
    a.then = atom(std::string_view("then"));
    a.comma = atom(std::string_view(","));

    // The well-known symbols (§6.1.5.1) are rooted by collect() itself;
    // their descriptions are atoms and so permanent on their own.
    a.symbol_to_primitive = symbol(atom(std::string_view("Symbol.toPrimitive")));
    a.symbol_to_string_tag = symbol(atom(std::string_view("Symbol.toStringTag")));
    a.symbol_iterator = symbol(atom(std::string_view("Symbol.iterator")));
    a.symbol_has_instance = symbol(atom(std::string_view("Symbol.hasInstance")));
    a.symbol_is_concat_spreadable = symbol(atom(std::string_view("Symbol.isConcatSpreadable")));
    a.symbol_match = symbol(atom(std::string_view("Symbol.match")));
    a.symbol_match_all = symbol(atom(std::string_view("Symbol.matchAll")));
    a.symbol_replace = symbol(atom(std::string_view("Symbol.replace")));
    a.symbol_search = symbol(atom(std::string_view("Symbol.search")));
    a.symbol_split = symbol(atom(std::string_view("Symbol.split")));
    a.symbol_species = symbol(atom(std::string_view("Symbol.species")));
    a.symbol_unscopables = symbol(atom(std::string_view("Symbol.unscopables")));
    a.symbol_async_iterator = symbol(atom(std::string_view("Symbol.asyncIterator")));
    a.symbol_dispose = symbol(atom(std::string_view("Symbol.dispose")));
    a.symbol_async_dispose = symbol(atom(std::string_view("Symbol.asyncDispose")));
}

// ------------------------------------------------------------ Persistent

Persistent::Persistent(Heap& heap, Value value)
    : m_heap(&heap)
    , m_value(value)
{
    m_heap->m_persistents.insert(this);
}

Persistent::~Persistent()
{
    if (m_heap != nullptr)
        m_heap->m_persistents.erase(this);
}

Persistent::Persistent(Persistent&& other) noexcept
    : m_heap(other.m_heap)
    , m_value(other.m_value)
{
    // The registry keys on the handle's address, so a move re-registers
    // the new address and forgets the old one; the moved-from handle is
    // left holding nothing and no longer roots anything.
    if (m_heap != nullptr) {
        m_heap->m_persistents.erase(&other);
        m_heap->m_persistents.insert(this);
    }
    other.m_heap = nullptr;
    other.m_value = Value();
}

Persistent& Persistent::operator=(Persistent&& other) noexcept
{
    if (this == &other)
        return *this;
    if (m_heap != nullptr)
        m_heap->m_persistents.erase(this);
    m_heap = other.m_heap;
    m_value = other.m_value;
    if (m_heap != nullptr) {
        m_heap->m_persistents.erase(&other);
        m_heap->m_persistents.insert(this);
    }
    other.m_heap = nullptr;
    other.m_value = Value();
    return *this;
}

}
