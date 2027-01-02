#pragma once

// The reader's bookmarks: a tree of folders and bookmarks under two roots, as
// Firefox and Chrome keep them — the bar's, shown under the toolbar, and the
// rest. It is kept in the profile as bookmarks.json, and goes to and comes
// from other browsers as the Netscape bookmarks file every one of them reads
// and writes. Pure data: nothing here draws or fetches.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace sashfold::ui {

struct BookmarkNode {
    std::uint64_t id = 0;
    bool folder = false;
    // A line between two groups of bookmarks, as the reader placed it: no
    // name, no address, nothing inside.
    bool separator = false;
    std::string title;
    std::string url; // a bookmark's address; empty for a folder
    std::int64_t added = 0; // seconds since the epoch; 0 when not known
    std::string icon; // the page's icon as PNG bytes; empty for none
    std::vector<BookmarkNode> children; // a folder's, in the reader's order
};

// When the bar is shown. An empty bar is not shown whatever this says:
// there is nothing on it.
enum class BookmarksBarMode : std::uint8_t {
    Always,
    NewTab, // on the new-tab page alone
    Never,
};

// What the bar shows of each bookmark, and how much of a name before it is
// cut short.
enum class BookmarksBarLook : std::uint8_t {
    IconsAndNames,
    IconsOnly, // a folder keeps its name: its icon says nothing of what is in it
    NamesOnly,
};
enum class BookmarksBarNames : std::uint8_t {
    Short,
    Medium,
    Long,
};

// The orders a folder's list can be shown in, and arranged in for good.
enum class BookmarkOrder : std::uint8_t {
    Arranged, // as the reader arranged them
    Name,
    Newest, // by when each was added, the latest first
    Oldest,
    MostVisited,
};

class Bookmarks {
public:
    static constexpr std::uint64_t bar_id = 1;
    static constexpr std::uint64_t other_id = 2;

    Bookmarks();

    BookmarkNode const& bar() const { return m_bar; }
    BookmarkNode const& other() const { return m_other; }
    BookmarkNode const* find(std::uint64_t id) const;
    // The first bookmark of an address, in tree order, the bar's first.
    BookmarkNode const* find_url(std::string_view url) const;
    // The folder a node is in; null for a root and for an id that is not there.
    BookmarkNode const* parent_of(std::uint64_t id) const;
    std::size_t count() const; // bookmarks, folders not counted

    // Into a folder, at a place among its children or at its end. 0 when the
    // folder is not one.
    std::uint64_t add_bookmark(std::uint64_t folder, std::string title, std::string url, std::int64_t added,
        std::optional<std::size_t> at = std::nullopt);
    std::uint64_t add_folder(std::uint64_t folder, std::string title, std::optional<std::size_t> at = std::nullopt);
    std::uint64_t add_separator(std::uint64_t folder, std::optional<std::size_t> at = std::nullopt);
    // A root stays; a folder goes with what is in it.
    bool remove(std::uint64_t id);
    bool rename(std::uint64_t id, std::string title);
    bool set_url(std::uint64_t id, std::string url);
    bool set_icon(std::uint64_t id, std::string png);
    // To a place in a folder: `at` counts the folder's children as they are
    // before the move. Not a root, and not a folder into itself or below.
    bool move(std::uint64_t id, std::uint64_t to_folder, std::size_t at);
    // A copy of a node put at a place in a folder, the original left where
    // it is: a folder with everything in it, each copy under an id of its
    // own. `at` counts the folder's children as they are. A folder may be
    // copied into itself: what goes there is what it held before. The copy's
    // id; 0 for a root, an id that is not there or a target that is no folder.
    std::uint64_t copy(std::uint64_t id, std::uint64_t to_folder, std::size_t at);
    // A folder's children by name, folders first, as a manager's "sort by
    // name" leaves them; what is inside its folders is left as it is.
    bool sort_by_name(std::uint64_t folder);
    // A folder's children in an order, for a list that shows them so: each
    // group between two separators is ordered by itself and the separators
    // stay where they are, so the reader's groups are kept; by name, folders
    // come first. `visits` says how often an address was gone to (for
    // MostVisited; without it nothing was). Empty for what is not a folder.
    using VisitCount = std::function<std::uint64_t(std::string const& url)>;
    std::vector<BookmarkNode const*> in_order(std::uint64_t folder, BookmarkOrder order, VisitCount const& visits = nullptr) const;
    // The same order made the folder's own.
    bool arrange(std::uint64_t folder, BookmarkOrder order, VisitCount const& visits = nullptr);
    // What remove() took away last can be put back where it stood, once:
    // the way back from a slip of the hand.
    bool can_undo_remove() const { return m_removed.has_value(); }
    std::string removed_name() const;
    bool undo_remove();

    // Every bookmark whose name or address holds the words, in tree order,
    // each with the folders it is under, outermost first.
    struct Found {
        BookmarkNode const* node = nullptr;
        std::vector<BookmarkNode const*> path;
    };
    std::vector<Found> search(std::string_view words) const;
    // The folders a node is under, outermost first; empty for a root.
    std::vector<BookmarkNode const*> path_of(std::uint64_t id) const;

    // Everything here replaced by what another tree holds — a dated copy put
    // back — as one more change to this one. When the bar is shown is the
    // reader's setting, not the copy's, and stays.
    void replace_with(Bookmarks other);

    BookmarksBarMode bar_mode() const { return m_bar_mode; }
    void set_bar_mode(BookmarksBarMode mode);
    BookmarksBarLook bar_look() const { return m_bar_look; }
    void set_bar_look(BookmarksBarLook look);
    BookmarksBarNames bar_names() const { return m_bar_names; }
    void set_bar_names(BookmarksBarNames names);
    // How many dated copies of the bookmarks the profile keeps (1 to 365).
    int backups_kept() const { return m_backups_kept; }
    void set_backups_kept(int count);

    // Moves with every change: what the window's loop saves by.
    std::uint64_t changes() const { return m_changes; }

    std::string to_json() const;
    // nullopt when the text is not a bookmarks file; ids are given afresh.
    static std::optional<Bookmarks> from_json(std::string_view text);

    // The Netscape bookmarks file: <DT><A HREF ADD_DATE ICON> and <DT><H3>
    // folders in nested <DL>s, the bar's folder marked
    // PERSONAL_TOOLBAR_FOLDER, a separator an <HR>.
    std::string to_netscape_html() const;
    // An import: while one is held, what is added is a source's, brought in
    // beside what is here. A bookmark whose address the tree held before the
    // import began is not added again (add_bookmark answers 0); a folder
    // named as one its parent held then is that folder; a separator goes
    // between things that came, and not among what was here already. So a
    // source brought in twice adds nothing the second time, and brought in
    // again later adds what is new in it. A folder the import made that got
    // nothing, because all that the source has in it was here, is taken away
    // again. (One import inside another is the outer one's.)
    class Importing {
    public:
        explicit Importing(Bookmarks& tree);
        ~Importing();
        Importing(Importing const&) = delete;
        Importing& operator=(Importing const&) = delete;

    private:
        Bookmarks& m_tree;
        bool m_began = false;
    };
    // How many bookmarks the last import left out as here already.
    std::size_t already_here() const { return m_already_here; }
    // What a file holds is added — nothing here is replaced, and nothing that
    // is here already is added again (Importing): the folder it marks as its
    // toolbar into the bar, the rest into the other bookmarks. The number of
    // bookmarks that came.
    std::size_t import_netscape_html(std::string_view html);
    // Another tree added to this one the same way: its bar onto the bar,
    // its other bookmarks into the others, folders and separators with
    // them. How the other tree's bar is set up is not taken.
    std::size_t import_tree(Bookmarks const& other);

private:
    BookmarkNode* find_mutable(std::uint64_t id);
    BookmarkNode* parent_of_mutable(std::uint64_t id);
    void touch() { ++m_changes; }
    // An import under way: what the tree held before it began — its
    // addresses, its folders (the roots too) and those of them that held
    // something — the folders something has come into since, those in which
    // a separator waits for the next thing to come, and the folders made.
    struct Import {
        std::unordered_set<std::string> urls;
        std::unordered_set<std::uint64_t> folders;
        std::unordered_set<std::uint64_t> had_children;
        std::unordered_set<std::uint64_t> came_into;
        std::unordered_set<std::uint64_t> separator_due;
        std::vector<std::uint64_t> made;
        std::size_t already = 0;
    };
    std::optional<Import> m_import;
    std::size_t m_already_here = 0;
    // Something is about to come into a folder: the separator that waited for it goes first.
    void coming_into(BookmarkNode& parent);

    BookmarkNode m_bar;
    BookmarkNode m_other;
    BookmarksBarMode m_bar_mode = BookmarksBarMode::Always;
    BookmarksBarLook m_bar_look = BookmarksBarLook::IconsAndNames;
    BookmarksBarNames m_bar_names = BookmarksBarNames::Medium;
    int m_backups_kept = 10;
    struct Removed {
        BookmarkNode node;
        std::uint64_t parent = 0;
        std::size_t at = 0;
    };
    std::optional<Removed> m_removed;
    std::uint64_t m_next_id = 3;
    std::uint64_t m_changes = 0;
};

}
