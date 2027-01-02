#include "ui/BrowserImpl.h"

// The window's side of the pages that have a process of their own: each page's
// line is read by a thread, which puts what the page says where the window
// looks for it and has the page's questions answered.

#if defined(__linux__)

#include "ui/DatabasesDoor.h"
#include "ui/PageLine.h"

#include "a11y/Copy.h"
#include "core/Json.h"
#include "ext/Mirror.h"
#include "gpu/MadePictures.h"
#include "platform/Accessibility.h"
#include "platform/HeldFile.h"
#include "platform/SharedMemory.h"

#endif

#include "ui/PageLineWords.h"

namespace sashfold::ui {

#if defined(__linux__)

using line::Line;
using line::Word;

// Where the two ends of each channel between two processes are. A process says
// what a port there is sent, and what it may say is what the end it has, or had
// until just now, was good for. From any thread. (It goes by a process's number
// and its line, and holds none: the last to let go of one waits for it.)
struct Browser::Impl::PortRoutes {
    struct Place {
        std::uint64_t process = 0;
        std::weak_ptr<Line> house;
        bool operator==(Place const& other) const { return process == other.process; }
    };
    struct Route {
        Place in[2];
        std::vector<std::uint64_t> had; // the processes an end was in before
        std::deque<std::pair<bindings::PortDeed, Place>> held;
        std::size_t held_bytes = 0;
    };
    static constexpr std::size_t most_held = 64u << 20; // for one channel
    std::mutex mutex;
    std::map<bindings::PortName, Route> routes;
    std::size_t clean_at = 1024;

    // The ends go from one process to the other, with a message that is about
    // to be delivered there. False, and nothing moved, when they are not its.
    bool move(std::vector<bindings::PortEnd> const& ports, Place const& from, Place const& to)
    {
        std::lock_guard<std::mutex> const lock(mutex);
        return move_locked(ports, from, to);
    }
    void say(bindings::PortDeed deed, Place const& from)
    {
        std::lock_guard<std::mutex> const lock(mutex);
        say_locked(std::move(deed), from);
    }

private:
    bool move_locked(std::vector<bindings::PortEnd> const& ports, Place const& from, Place const& to);
    void say_locked(bindings::PortDeed deed, Place const& from);
};

struct Browser::Impl::WebProcess {
    std::uint64_t const number;
    std::shared_ptr<PortRoutes> const ports;
    std::shared_ptr<platform::PageProcess> process;
    std::shared_ptr<Line> house;
    std::shared_ptr<gpu::MadePictures> made = std::make_shared<gpu::MadePictures>(gpu::made_pictures());
    std::atomic<bool> over { false };
    std::vector<std::uint8_t> const greeted;
    std::thread hears;

    WebProcess(std::uint64_t its_number, std::shared_ptr<PortRoutes> routes, std::unique_ptr<platform::PageProcess> its)
        : number(its_number)
        , ports(std::move(routes))
        , process(std::move(its))
        , house(std::make_shared<Line>(std::shared_ptr<platform::MessagePipe>(process, &process->pipe())))
        , greeted(greeting(number))
        , hears([this] {
            while (std::optional<line::Message> const heard = house->next())
                hear(*heard);
            over = true;
        })
    {
        house->say(Word::Hello, 0, greeted);
        tell_assisted();
    }
    // What a process that began now would be told.
    static std::vector<std::uint8_t> greeting(std::uint64_t number)
    {
        line::Greeting is;
        is.process = number;
        is.system_fonts = text::FontManager::instance().system_fonts();
        is.memory_ceiling = platform::MemoryWatch::ceiling();
        // A page's process paints with the processor, into memory the window
        // reads, and the window's one device lays the parts: a device of its
        // own in every such process cost about 50 MB each and made pages no
        // faster to load. (SASHFOLD_GPU_PAINT=process gives each one, to
        // measure against.)
        static bool const own_devices = [] {
            char const* const asked = std::getenv("SASHFOLD_GPU_PAINT");
            return asked != nullptr && std::string_view(asked) == "process";
        }();
        if (std::optional<gpu::DeviceIdentity> const device = gpu::made_pictures()->device(); own_devices && device && gpu::raster::page_painter())
            is.paints = line::Greeting::One { *device };
        if (std::optional<gpu::DeviceIdentity> const device = gpu::shared_picture_taker())
            is.takes = line::Greeting::One { *device };
        return line::written(is);
    }
    ~WebProcess()
    {
        house->end();
        hears.join();
    }
    WebProcess(WebProcess const&) = delete;
    WebProcess& operator=(WebProcess const&) = delete;

    // The window's thread: whether an assistive tool is there, when it is
    // other than what the process was told last.
    bool assisted = false;
    void tell_assisted()
    {
        if (bool const now = platform::accessibility_wanted(); std::exchange(assisted, now) != now)
            house->say(Word::Assisted, 0, line::written(line::Flag { now }));
    }

    std::map<std::uint64_t, std::unique_ptr<platform::PrintRequest>> printed; // hears' alone
    void hear(line::Message const& message)
    {
        if (message.word == Word::Print) {
            std::optional<line::Job> job = line::read<line::Job>(message.bytes);
            std::unique_ptr<platform::PrintRequest> begun
                = job && printed.size() < 256 ? print_pdf({ std::move(job->title), std::move(job->pdf), {} }) : nullptr;
            house->answer(message.number, line::written(line::Flag { begun != nullptr }));
            if (begun)
                printed[message.of] = std::move(begun);
        } else if (message.word == Word::AskPrinted) {
            auto const found = printed.find(message.of);
            line::JobIs const is { found != printed.end() ? found->second->outcome() : platform::PrintRequest::Outcome::Unavailable };
            if (found != printed.end() && is.is != platform::PrintRequest::Outcome::Pending)
                printed.erase(found);
            house->answer(message.number, line::written(is));
        } else if (message.word == Word::Port) {
            if (std::optional<bindings::PortDeed> deed = line::read<bindings::PortDeed>(message.bytes))
                ports->say(std::move(*deed), { number, house });
        } else if (message.word == Word::PictureDone) {
            made->done(message.of);
        } else if (message.word == Word::AskPicture) {
            line::PictureMade is;
            gpu::SharedPlanes::Plane plane;
            if (std::optional<line::Picture> const wanted = line::read<line::Picture>(message.bytes))
                is.number = made->make(wanted->kind, wanted->device, wanted->width, wanted->height, plane);
            platform::Descriptor const file(plane.descriptor);
            is.allocation_size = plane.allocation_size;
            is.memory_type = plane.memory_type;
            is.width = plane.width;
            is.height = plane.height;
            int const beside = file.get();
            house->answer(message.number, line::written(is), { &beside, is.number != 0 && beside >= 0 ? 1u : 0u });
        }
    }
};

bool Browser::Impl::PortRoutes::move_locked(std::vector<bindings::PortEnd> const& ports, Place const& from, Place const& to)
{
    for (bindings::PortEnd const& one : ports) {
        auto const found = routes.find(one.of);
        if (one.end > 1 || (found == routes.end() ? one.of.process != from.process : !(found->second.in[one.end] == from))) {
            std::cerr << "a page's process gave away a port that is not its own\n";
            return false;
        }
    }
    if (routes.size() > clean_at) {
        std::erase_if(routes, [](auto const& one) { return one.second.in[0].house.expired() && one.second.in[1].house.expired(); });
        clean_at = std::max<std::size_t>(1024, routes.size() * 2);
    }
    for (bindings::PortEnd const& one : ports) {
        auto const [at, made] = routes.try_emplace(one.of);
        Route& route = at->second;
        if (made)
            route.in[0] = route.in[1] = from; // (its maker has both until now)
        if (!(from == to) && std::find(route.had.begin(), route.had.end(), from.process) == route.had.end())
            route.had.push_back(from.process);
        route.in[one.end] = to;
        std::deque<std::pair<bindings::PortDeed, Place>> const held = std::exchange(route.held, {});
        route.held_bytes = 0;
        for (auto const& [deed, its] : held)
            say_locked(deed, its);
    }
    return true;
}

void Browser::Impl::PortRoutes::say_locked(bindings::PortDeed deed, Place const& from)
{
    if (deed.to.end > 1)
        return;
    auto found = routes.find(deed.to.of);
    if (found == routes.end()) {
        if (deed.to.of.process != from.process)
            return; // (closed since)
        found = routes.try_emplace(deed.to.of).first;
        found->second.in[0] = found->second.in[1] = from;
    }
    Route& route = found->second;
    if (!(route.in[0] == from) && !(route.in[1] == from) && std::find(route.had.begin(), route.had.end(), from.process) == route.had.end()) {
        std::cerr << "a page's process spoke for a port that is not its own\n";
        return;
    }
    Place const to = route.in[deed.to.end];
    std::shared_ptr<Line> const house = to.house.lock();
    if (!house) {
        routes.erase(found); // (its process is gone, and the port)
        return;
    }
    if (to == from) {
        // The end it is for has left there, and the message it goes with has
        // not come by here yet.
        route.held_bytes += deed.message.size() + 128;
        if (route.held_bytes <= most_held)
            route.held.push_back({ std::move(deed), from });
        return;
    }
    if (!move_locked(deed.ports, from, to))
        return;
    house->say(Word::Port, 0, line::written(deed));
    if (deed.closed)
        routes.erase(deed.to.of);
}

bool Browser::Impl::move_ports(std::vector<bindings::PortEnd> const& ports, std::shared_ptr<WebProcess> const& from, std::shared_ptr<WebProcess> const& to)
{
    return ports.empty() || (from && to && port_routes && port_routes->move(ports, { from->number, from->house }, { to->number, to->house }));
}

// The process that the pages of each site are in, by its container and its
// name. From any thread.
struct Browser::Impl::SiteProcesses {
    std::mutex mutex;
    std::map<std::string, std::weak_ptr<WebProcess>> of;
    std::uint64_t last = 0; // given to a process, which is known by it

    static std::string called(std::string_view container, std::string_view site) { return std::string(container) + '\n' + std::string(site); }
    std::shared_ptr<WebProcess> find(std::string const& name)
    {
        std::lock_guard<std::mutex> const lock(mutex);
        auto const found = of.find(name);
        std::shared_ptr<WebProcess> process = found == of.end() ? nullptr : found->second.lock();
        return process && !process->over ? process : nullptr;
    }
    // Whether that process is to be the site's: unless another is.
    bool take(std::string const& name, std::shared_ptr<WebProcess> const& process)
    {
        std::lock_guard<std::mutex> const lock(mutex);
        std::weak_ptr<WebProcess>& known = of[name];
        if (std::shared_ptr<WebProcess> const now = known.lock(); now && !now->over && now != process)
            return false;
        known = process;
        return true;
    }
};

// The pages' lines that hear what there is of extensions, and what they heard
// last. Told from whichever thread changed something.
struct Browser::Impl::ExtensionsTold {
    std::mutex mutex;
    std::vector<std::weak_ptr<Line>> lines;
    std::vector<std::uint8_t> last;

    // A line's first word, or what has changed to all of them.
    void tell(ext::Store& store, std::shared_ptr<Line> const& begins = nullptr)
    {
        std::lock_guard<std::mutex> const lock(mutex);
        std::erase_if(lines, [](std::weak_ptr<Line> const& one) { return one.expired(); });
        if (lines.empty() && !begins)
            return;
        std::vector<std::uint8_t> now = ext::encode(ext::mirror_of(store));
        if (now != last) {
            last = std::move(now);
            for (std::weak_ptr<Line> const& one : lines) {
                if (std::shared_ptr<Line> const line = one.lock())
                    line->say(Word::Extensions, 0, last);
            }
        }
        if (begins) {
            begins->say(Word::Extensions, 0, last);
            lines.push_back(begins);
        }
    }
};

// One page's line, from the window's end. It answers for as long as the page
// or a worker of it holds the other.
struct Browser::Impl::Served {
    Impl& shell;
    std::shared_ptr<Engine> const engine;
    std::shared_ptr<Line> const line;
    std::shared_ptr<WebProcess> const process;
    std::uint64_t const tab; // as extensions number it
    bool const private_tab;
    std::shared_ptr<ext::Store> const store;
    std::shared_ptr<loading::Desk> const desk;
    std::shared_ptr<SecurityKeyRequests> const keys;
    std::shared_ptr<PageDialogs> const dialogs;
    PictureReader reader;
    std::atomic<bool> over { false }; // the page is gone
    std::atomic<bool> ended { false }; // and all that was its is put away
    std::atomic<std::uint64_t> dialogs_over { 0 }; // the last that needs no answer

    // The most connections of a kind one page may have.
    static constexpr std::size_t most_connections = 4096;
    std::mutex mutex;
    std::map<std::uint64_t, std::shared_ptr<files::Connection>> files;
    struct Session {
        std::shared_ptr<idb::Databases> databases;
        std::shared_ptr<databases::Connection> connection;
    };
    std::map<std::uint64_t, Session> sessions;
    std::map<std::uint64_t, std::shared_ptr<platform::AudioDevice>> sounds;
    std::map<std::uint64_t, std::uint64_t> ceremonies; // the page's number, and the window's
    std::map<std::uint64_t, std::uint64_t> members; // the same, on the extensions' bus
    // The page's documents that the system's assistive tools have.
    struct Tree {
        std::shared_ptr<a11y::Copy> copy;
        std::shared_ptr<platform::AccessibleDocument> link;
    };
    std::map<std::uint64_t, Tree> trees;

    // Rung, from any thread, when there is an event for one of the members.
    // (It may still be in somebody's hand when this is gone.)
    struct Bell {
        std::mutex mutex;
        std::function<void()> ring;
    };
    std::shared_ptr<Bell> const bell = std::make_shared<Bell>();
    static constexpr std::uint64_t k_extensions = 10; // the strands of what extensions do, and of what they hear
    static constexpr std::uint64_t k_events = 11;

    line::Strands strands { 4 };
    std::thread hears;

    Served(Impl& its_shell, std::shared_ptr<Engine> its, std::shared_ptr<WebProcess> in, loading::Desk::Of whose)
        : shell(its_shell)
        , engine(std::move(its))
        , line(engine->line)
        , process(std::move(in))
        , tab(static_cast<std::uint64_t>(whose.tab))
        , private_tab(is_private(engine->container))
        , store(shell.extensions)
        , desk(std::make_shared<loading::Desk>(shell.loader, shell.errands, std::move(whose),
              [to = line](std::vector<std::uint8_t> bytes) { to->say(Word::ToLoader, 0, bytes); }))
        , keys(shell.security_keys)
        , dialogs(shell.dialogs)
        , reader([to = line](std::uint64_t number) { to->say(Word::LetGo, number); }, process->made)
    {
        engine->capture->tell([to = line](std::vector<std::uint8_t> bytes) { to->say(Word::ToCapture, 0, bytes); });
        bell->ring = [this] { strands.submit(k_events, [this] { hand_events(); }); };
        hears = std::thread([this] { run(); });
    }
    // The line has been ended, or has ended by itself.
    ~Served() { hears.join(); }
    Served(Served const&) = delete;
    Served& operator=(Served const&) = delete;

    void run()
    {
        while (std::optional<line::Message> heard = line->next())
            hear(std::move(*heard));
        desk->close();
        engine->capture->close_all();
        keys->cancel_owner(engine.get());
        {
            std::lock_guard<std::mutex> const lock(bell->mutex);
            bell->ring = nullptr;
        }
        std::map<std::uint64_t, std::uint64_t> there;
        std::map<std::uint64_t, Tree> trees_gone;
        {
            std::lock_guard<std::mutex> const lock(mutex);
            files.clear();
            sessions.clear();
            sounds.clear();
            there.swap(members);
            trees_gone.swap(trees);
            over = true; // none of these begins any more
        }
        for (auto const& [number, id] : there)
            leaves(id);
        for (auto const& [number, tree] : trees_gone)
            tree_over(tree);
        // (One that had not reached the page is said to have failed by the
        // window too, which its caller makes nothing of.)
        std::set<std::pair<std::uint64_t, std::uint64_t>> unanswered;
        {
            std::lock_guard<std::mutex> const lock(engine->mutex);
            unanswered.swap(engine->replies_awaited);
        }
        for (auto const& [to, reply] : unanswered)
            reply_to_extension(*store, nullptr, to, reply, true, "The tab was closed.");
        {
            std::lock_guard<std::mutex> const lock(engine->mutex);
            engine->lost = !engine->finished && !engine->stopping;
            engine->finished = true;
            engine->waits_for_sign_in = false;
        }
        ended = true;
        wake();
    }
    void leaves(std::uint64_t id) const
    {
        store->native_ports().left(id);
        store->bus().leave(id);
    }
    static void tree_over(Tree const& tree)
    {
        tree.copy->end();
        platform::with_accessibility([&](platform::Accessibility& bridge) { bridge.remove_document(tree.link); });
    }
    // A document of the page's, which begins with the first that is said of it.
    void take_tree(std::uint64_t number, std::vector<std::uint8_t> const& bytes)
    {
        std::optional<line::TreeIs> is = line::read<line::TreeIs>(bytes);
        std::optional<a11y::Change> change = is && !is->change.empty() ? a11y::decode_change(is->change) : std::nullopt;
        if (!is || (!is->change.empty() && !change))
            return refuse("a tree");
        platform::AccessibleDocument::View view;
        view.scroll_x = is->scroll_x;
        view.scroll_y = is->scroll_y;
        view.shown = is->shown && engine->seen->load();
        view.loading = is->loading;
        view.url = std::move(is->url);
        view.mime_type = std::move(is->mime_type);
        view.title = std::move(is->title);
        for (std::string* const text : { &view.url, &view.mime_type, &view.title })
            a11y::mend(*text);
        Tree tree;
        bool made = false;
        {
            std::lock_guard<std::mutex> const lock(mutex);
            constexpr std::size_t most_trees = 64;
            auto found = trees.find(number);
            if (found == trees.end()) {
                if (over || trees.size() >= most_trees || !change)
                    return;
                made = true;
                tree.copy = std::make_shared<a11y::Copy>(engine->number, [to = std::weak_ptr<Line>(line), number](std::uint64_t question, a11y::Question const& asked) {
                    if (std::shared_ptr<Line> const its = to.lock())
                        its->say(Word::AskTree, number, line::written(line::TreeQuestion { question, asked }));
                });
                tree.link = std::make_shared<platform::AccessibleDocument>();
                tree.link->bridge = tree.copy;
                tree.link->page = engine->number;
            } else {
                tree = found->second;
            }
        }
        if (change && !tree.copy->take(std::move(*change)))
            return refuse("a tree that is none");
        tree.link->set_view(std::move(view));
        if (!made)
            return platform::wake_accessibility();
        {
            std::lock_guard<std::mutex> const lock(mutex);
            if (over)
                return;
            trees.emplace(number, tree);
        }
        platform::with_accessibility([&](platform::Accessibility& bridge) { bridge.add_document(tree.link); });
    }
    // What was left on the bus for the page's members, in the order it was.
    void hand_events()
    {
        std::map<std::uint64_t, std::uint64_t> numbers; // by the bus's
        std::vector<std::uint64_t> ids;
        {
            std::lock_guard<std::mutex> const lock(mutex);
            for (auto const& [number, id] : members) {
                numbers[id] = number;
                ids.push_back(id);
            }
        }
        std::uint64_t const last = store->bus().last_event();
        while (std::optional<std::pair<std::uint64_t, std::string>> const event = store->bus().take_first(ids, last))
            line->say(Word::ToExtension, numbers[event->first], { reinterpret_cast<std::uint8_t const*>(event->second.data()), event->second.size() });
    }
    void wake() const
    {
        if (engine->wake_shell)
            engine->wake_shell();
    }
    // What is no message a page of ours would send: the page is let go.
    void refuse(char const* what)
    {
        std::cerr << "a page's process said " << what << " that could not be read\n";
        line->end();
    }

    void hear(line::Message message)
    {
        switch (message.word) {
        case Word::Said: {
            std::optional<Said> said = said::decode_said(message.bytes.data(), message.bytes.size());
            if (!said)
                return refuse("something of itself");
            {
                std::lock_guard<std::mutex> const lock(engine->mutex);
                engine->take_said(std::move(*said));
            }
            return wake();
        }
        case Word::Where: {
            std::optional<Where> where = said::decode_where(message.bytes.data(), message.bytes.size());
            if (!where)
                return refuse("where it is");
            std::lock_guard<std::mutex> const lock(engine->mutex);
            engine->take_where(std::move(*where));
            return;
        }
        case Word::Drawn: return take_drawn(std::move(message));
        case Word::Fullscreen:
            if (std::optional<line::Flag> const entered = line::read<line::Flag>(message.bytes)) {
                std::lock_guard<std::mutex> const lock(engine->mutex);
                engine->fullscreen_now = entered->is;
            }
            return wake();
        case Word::WaitsForSignIn:
            if (std::optional<line::Flag> const waits = line::read<line::Flag>(message.bytes))
                engine->waits_for_sign_in = waits->is;
            return;
        case Word::Ended: {
            {
                std::lock_guard<std::mutex> const lock(engine->mutex);
                engine->lost = !engine->stopping;
                engine->finished = true;
            }
            return wake();
        }
        case Word::ExtensionPageBegins: store->requests().page_begins(static_cast<std::int64_t>(tab)); return;
        case Word::DialogOver: dialogs_over = std::max<std::uint64_t>(dialogs_over, message.of); return;
        default: break;
        }
        // The rest may take a while: in order within each connection, and
        // beside all others.
        std::uint64_t of = 0;
        switch (message.word) {
        case Word::OpenFiles:
        case Word::AskFiles:
        case Word::FilesOver: of = 1 + message.of * 16; break;
        case Word::OpenDatabase:
        case Word::AskDatabase:
        case Word::DatabaseOver: of = 2 + message.of * 16; break;
        case Word::AskProfile: of = 3; break;
        case Word::AskCapture: of = 4; break;
        case Word::OpenGiven: of = 5; break;
        case Word::AskReader: of = 6; break;
        case Word::AskKey:
        case Word::KeyOver: of = 7; break;
        case Word::Loader:
        case Word::LoaderOver: of = 8; break;
        case Word::OpenSound:
        case Word::AskSound:
        case Word::SoundOver: of = 9 + message.of * 16; break;
        case Word::JoinExtension:
        case Word::NameExtension:
        case Word::LeaveExtension:
        case Word::ExtensionReply:
        case Word::ExtensionShows:
        case Word::ExtensionNavigates:
        case Word::AskExtension: of = k_extensions; break;
        case Word::AskExtensionRows: of = 12; break;
        case Word::AskExtensionFile: of = 13; break;
        case Word::Tree:
        case Word::TreeOver:
        case Word::TreeReply: of = 14; break;
        default: return refuse("a word");
        }
        strands.submit(of, [this, message = std::make_shared<line::Message>(std::move(message))] { answer(*message); });
    }

    void take_drawn(line::Message message)
    {
        std::optional<line::Drawn> is = line::read<line::Drawn>(message.bytes);
        if (!is || is->blocks.size() != message.files.size())
            return refuse("a picture");
        SaidDrawn said;
        said.bytes = std::move(is->bytes);
        for (std::size_t i = 0; i < message.files.size(); ++i) {
            std::shared_ptr<platform::SharedBlock> block = platform::SharedBlock::take(message.files[i].release(), static_cast<std::size_t>(is->blocks[i]));
            if (!block)
                return refuse("a picture's memory");
            said.along.emplace_back(std::move(block));
        }
        std::optional<PageDrawn> drawn = reader.read(said);
        if (!drawn)
            return refuse("a picture");
        {
            std::lock_guard<std::mutex> const lock(engine->mutex);
            engine->take_drawn(std::move(*drawn), is->whole);
        }
        wake();
    }

    std::shared_ptr<ext::Loaded const> its(std::string const& extension) const; // one that works in this tab
    std::uint64_t member(std::uint64_t number); // the bus's number for it; 0 for none
    void joins(std::uint64_t number, line::Member is);
    line::CallIs calls(std::uint64_t id, line::Call const& call);
    void replies(line::Reply const& reply);
    void follows(line::Navigates const& navigates);

    void answer(line::Message const& message)
    {
        auto const text = [&] { return std::string(message.bytes.begin(), message.bytes.end()); };
        auto const with_file = [&](std::vector<std::uint8_t> const& bytes, std::shared_ptr<platform::HeldFile> const& file) {
            int const beside = file ? file->descriptor() : -1;
            line->answer(message.number, bytes, { &beside, beside >= 0 ? 1u : 0u });
        };
        switch (message.word) {
        case Word::AskProfile: line->answer(message.number, shell.answer_at_door(*engine, message.bytes)); break;
        case Word::OpenFiles: {
            if (engine->site && !engine->site->may_store_in(text(), "the files")) {
                line->answer(message.number, {});
                break;
            }
            std::shared_ptr<files::Connection> made = shell.files_connection(*engine, text());
            {
                std::lock_guard<std::mutex> const lock(mutex);
                if (files.size() < most_connections)
                    files.try_emplace(message.of, std::move(made));
            }
            line->answer(message.number, {});
            break;
        }
        case Word::AskFiles: {
            std::shared_ptr<files::Connection> asked;
            {
                std::lock_guard<std::mutex> const lock(mutex);
                if (auto const found = files.find(message.of); found != files.end())
                    asked = found->second;
            }
            files::Answered const answered = asked ? asked->answer(message.bytes) : files::Answered {};
            with_file(answered.bytes, answered.file);
            break;
        }
        case Word::FilesOver: {
            std::lock_guard<std::mutex> const lock(mutex);
            files.erase(message.of);
            break;
        }
        case Word::OpenDatabase: {
            if (engine->site && !engine->site->may_store_in(text(), "the databases")) {
                line->answer(message.number, {});
                break;
            }
            Session made;
            made.databases = idb::databases_of(shell.kept_databases(engine->container, text()));
            made.connection = std::make_shared<databases::Connection>(*made.databases,
                [to = line, of = message.of](std::vector<std::uint8_t> bytes) { to->say(Word::ToDatabase, of, bytes); });
            {
                std::lock_guard<std::mutex> const lock(mutex);
                if (sessions.size() < most_connections)
                    sessions.try_emplace(message.of, std::move(made));
            }
            line->answer(message.number, {});
            break;
        }
        case Word::AskDatabase: {
            Session asked;
            {
                std::lock_guard<std::mutex> const lock(mutex);
                if (auto const found = sessions.find(message.of); found != sessions.end())
                    asked = found->second;
            }
            line->answer(message.number, asked.connection ? asked.connection->answer(message.bytes) : std::vector<std::uint8_t> {});
            break;
        }
        case Word::DatabaseOver: {
            Session gone; // let go past the lock
            std::lock_guard<std::mutex> const lock(mutex);
            if (auto found = sessions.extract(message.of))
                gone = std::move(found.mapped());
            break;
        }
        case Word::Tree: take_tree(message.of, message.bytes); break;
        case Word::TreeOver: {
            Tree gone;
            {
                std::lock_guard<std::mutex> const lock(mutex);
                if (auto found = trees.extract(message.of))
                    gone = std::move(found.mapped());
            }
            if (gone.link)
                tree_over(gone);
            break;
        }
        case Word::TreeReply: {
            std::optional<line::TreeReply> reply = line::read<line::TreeReply>(message.bytes);
            if (!reply)
                return refuse("an answer about its tree");
            std::shared_ptr<a11y::Copy> of;
            {
                std::lock_guard<std::mutex> const lock(mutex);
                if (auto const found = trees.find(message.of); found != trees.end())
                    of = found->second.copy;
            }
            if (of)
                of->take_reply(reply->number, std::move(reply->is));
            break;
        }
        case Word::AskCapture: {
            capture::Answered const answered = engine->capture->answer(message.bytes);
            int const beside = answered.block ? answered.block->descriptor() : -1;
            line->answer(message.number, line::written(line::WithBlock { answered.bytes, beside >= 0 ? answered.block->bytes().size() : 0 }),
                { &beside, beside >= 0 ? 1u : 0u });
            break;
        }
        case Word::OpenGiven: {
            std::optional<line::Flag> const now = line::read<line::Flag>(message.bytes);
            platform::FileAtHand::Opening const opening
                = engine->given->open(message.of, now && now->is ? platform::FileAtHand::As::ItIsNow : platform::FileAtHand::As::ItWas);
            with_file(line::written(line::Flag { opening.gone }), opening.file);
            break;
        }
        case Word::AskReader: {
            line::DialogAnswer answer;
            if (std::optional<line::Dialog> asked = line::read<line::Dialog>(message.bytes)) {
                std::optional<PageDialogAnswer> given = dialogs->planned(asked->is);
                if (!given)
                    given = dialogs->ask(engine.get(), std::move(asked->is), [this, of = message.of] { return over || engine->stopping || dialogs_over >= of; });
                answer.is = std::move(*given);
            }
            line->answer(message.number, line::written(answer));
            break;
        }
        case Word::AskKey: {
            std::optional<line::Key> const asked = line::read<line::Key>(message.bytes);
            if (!asked)
                break;
            // (A frame of another site is in this process too, and its keys
            // are asked for as a frame's.)
            if (!asked->cross_origin && !engine->may_speak_for(asked->origin, "a key")) {
                line->say(Word::KeyDone, message.of, line::written(auth::Outcome {}));
                break;
            }
            std::uint64_t const id = keys->start(engine.get(), { asked->site, asked->origin, asked->cross_origin }, asked->request,
                [to = line, of = message.of](auth::Outcome const& outcome) { to->say(Word::KeyDone, of, line::written(outcome)); });
            std::lock_guard<std::mutex> const lock(mutex);
            ceremonies[message.of] = id;
            break;
        }
        case Word::KeyOver: {
            std::optional<line::Flag> const by_page = line::read<line::Flag>(message.bytes);
            std::uint64_t id = 0;
            {
                std::lock_guard<std::mutex> const lock(mutex);
                if (auto const found = ceremonies.extract(message.of))
                    id = found.mapped();
            }
            if (id != 0)
                keys->cancel(id, by_page && by_page->is);
            break;
        }
        case Word::OpenSound: {
            line::SoundIs is;
            std::optional<line::SoundFormat> const wanted = line::read<line::SoundFormat>(message.bytes);
            if (wanted && wanted->channels >= 1 && wanted->channels <= 32 && wanted->rate >= 1000 && wanted->rate <= 768000) {
                std::shared_ptr<platform::AudioDevice> made = platform::AudioDevice::open({ wanted->rate, wanted->channels }, "Sashfold", is.error);
                std::lock_guard<std::mutex> const lock(mutex);
                is.ok = made && !over && sounds.size() < 64 && sounds.try_emplace(message.of, made).second;
            }
            line->answer(message.number, line::written(is));
            break;
        }
        case Word::AskSound: {
            std::shared_ptr<platform::AudioDevice> device;
            {
                std::lock_guard<std::mutex> const lock(mutex);
                if (auto const found = sounds.find(message.of); found != sounds.end())
                    device = found->second;
            }
            line::SoundIs is;
            if (std::optional<line::Sound> const asked = line::read<line::Sound>(message.bytes); asked && device) {
                using What = line::Sound::What;
                if (asked->what == What::Write) {
                    std::size_t const whole = sizeof(float) * device->format().channels;
                    std::vector<float> samples(asked->samples.size() / whole * device->format().channels);
                    if (!samples.empty()) {
                        std::memcpy(samples.data(), asked->samples.data(), samples.size() * sizeof(float));
                        is.took = device->write(samples);
                    }
                } else if (asked->what == What::Pause) {
                    device->set_paused(asked->value != 0);
                } else if (asked->what == What::Volume) {
                    device->set_volume(std::isfinite(asked->value) ? std::clamp(asked->value, 0.0, 1.0) : 0);
                } else if (asked->what == What::Flush) {
                    device->flush();
                }
                platform::AudioClock const heard = device->clock();
                is.ok = device->ok();
                is.room = device->writable_frames();
                is.timed = heard.valid;
                is.written = heard.written_seconds;
                is.played = heard.played_seconds;
                is.latency = heard.latency_seconds;
            }
            if (message.number != 0)
                line->answer(message.number, line::written(is));
            break;
        }
        case Word::SoundOver: {
            std::shared_ptr<platform::AudioDevice> gone; // closed past the lock
            std::lock_guard<std::mutex> const lock(mutex);
            if (auto found = sounds.extract(message.of))
                gone = std::move(found.mapped());
            break;
        }
        case Word::JoinExtension:
            if (std::optional<line::Member> member = line::read<line::Member>(message.bytes))
                joins(message.of, std::move(*member));
            break;
        case Word::NameExtension:
            if (std::optional<line::Named> named = line::read<line::Named>(message.bytes))
                store->bus().name_document(member(message.of), std::move(named->document), std::move(named->origin));
            break;
        case Word::LeaveExtension: {
            std::uint64_t id = 0;
            {
                std::lock_guard<std::mutex> const lock(mutex);
                if (auto const found = members.extract(message.of))
                    id = found.mapped();
            }
            if (id != 0)
                leaves(id);
            break;
        }
        case Word::AskExtension: {
            line::CallIs is;
            if (std::optional<line::Call> const call = line::read<line::Call>(message.bytes))
                is = calls(member(message.of), *call);
            else
                is.error = "The call could not be read.";
            line->answer(message.number, line::written(is));
            break;
        }
        case Word::ExtensionReply:
            if (std::optional<line::Reply> const reply = line::read<line::Reply>(message.bytes))
                replies(*reply);
            break;
        case Word::ExtensionShows:
            if (std::optional<line::Shows> shows = line::read<line::Shows>(message.bytes))
                store->bus().tab_shows(tab, std::move(shows->address), std::move(shows->title), shows->loading);
            break;
        case Word::ExtensionNavigates:
            if (std::optional<line::Navigates> const navigates = line::read<line::Navigates>(message.bytes))
                follows(*navigates);
            break;
        case Word::AskExtensionRows: {
            std::optional<asks::MenuPlace> const place = line::read<asks::MenuPlace>(message.bytes);
            line->answer(message.number, line::written(place ? extension_rows(*store, private_tab, *place) : line::Rows {}));
            break;
        }
        case Word::AskExtensionFile: {
            line::FileIs is;
            std::optional<line::File> const asked = line::read<line::File>(message.bytes);
            if (std::shared_ptr<ext::Loaded const> const loaded = asked ? its(asked->extension) : nullptr)
                is.bytes = loaded->package.read(asked->path, std::size_t { 64 } << 20, true);
            line->answer(message.number, line::written(is));
            break;
        }
        case Word::Loader: desk->hear(message.bytes); break;
        case Word::LoaderOver: desk->close(); break;
        default: break;
        }
    }
};

// --- Extensions. The page is a stranger here as everywhere: it speaks for the
// members it has joined and for no other, in its own tab.

std::shared_ptr<ext::Loaded const> Browser::Impl::Served::its(std::string const& extension) const
{
    std::optional<ext::Installed> const installed = store->find(extension);
    return installed && installed->works_in(private_tab) ? store->open(extension) : nullptr;
}

std::uint64_t Browser::Impl::Served::member(std::uint64_t number)
{
    std::lock_guard<std::mutex> const lock(mutex);
    auto const found = members.find(number);
    return found == members.end() ? 0 : found->second;
}

void Browser::Impl::Served::joins(std::uint64_t number, line::Member is)
{
    std::shared_ptr<ext::Loaded const> const loaded = its(is.extension);
    // (A page of the web has frames of an extension that lets it, and of no other.)
    if (!loaded || (is.own_page && loaded->manifest.web_accessible_resources.empty()))
        return;
    ext::Context joining;
    joining.extension = std::move(is.extension);
    joining.kind = is.own_page ? ext::ContextKind::Page : ext::ContextKind::Content;
    joining.tab = tab;
    joining.frame = is.frame;
    joining.url = std::move(is.url);
    joining.origin = std::move(is.origin);
    joining.document = std::move(is.document);
    joining.private_tab = private_tab;
    joining.user_script = is.user_script && !is.own_page;
    std::uint64_t const id = store->bus().join(std::move(joining), [its = bell] {
        std::lock_guard<std::mutex> const lock(its->mutex);
        if (its->ring)
            its->ring();
    });
    bool taken = false;
    {
        std::lock_guard<std::mutex> const lock(mutex);
        taken = !over && members.size() < most_connections && members.try_emplace(number, id).second;
    }
    if (!taken)
        return leaves(id);
    // (What was left for it before it was known by its number.)
    strands.submit(k_events, [this] { hand_events(); });
}

line::CallIs Browser::Impl::Served::calls(std::uint64_t id, line::Call const& call)
{
    std::optional<ext::Context> const caller = id != 0 ? store->bus().context(id) : std::nullopt;
    line::CallIs is;
    if (caller && caller->kind != ext::ContextKind::Content && ext::is_shell_method(call.method)) {
        // The shell's to answer, in its own turn: the answer comes as a reply.
        is.pending = store->bus().new_id();
        {
            std::lock_guard<std::mutex> const lock(engine->mutex);
            engine->extension_calls.push_back(asks::encode(asks::ExtensionCall { id, is.pending, call.method, call.arguments }));
        }
        wake();
        return is;
    }
    ext::ApiAnswer answer = ext::answer_call(*store, id, call.method, call.arguments);
    is.json = std::move(answer.json);
    is.error = std::move(answer.error);
    is.pending = answer.pending;
    return is;
}

void Browser::Impl::Served::replies(line::Reply const& reply)
{
    {
        std::lock_guard<std::mutex> const lock(engine->mutex);
        if (engine->replies_awaited.erase({ reply.to, reply.reply }) == 0)
            return;
    }
    if (reply.failed || JsonValue::parse(reply.is))
        reply_to_extension(*store, nullptr, reply.to, reply.reply, reply.failed, reply.is);
    else
        reply_to_extension(*store, nullptr, reply.to, reply.reply, true, "The page's answer could not be read.");
}

void Browser::Impl::Served::follows(line::Navigates const& navigates)
{
    static constexpr std::string_view names[] = { "onBeforeNavigate", "onCommitted", "onDOMContentLoaded", "onCompleted", "onErrorOccurred",
        "onReferenceFragmentUpdated", "onHistoryStateUpdated" };
    std::optional<JsonValue> const details = JsonValue::parse(navigates.details);
    JsonValue const* const named = details && details->is_object() ? details->get("tabId") : nullptr;
    if (std::find(std::begin(names), std::end(names), navigates.name) == std::end(names) || !named || !named->is_number()
        || named->as_number() != static_cast<double>(tab))
        return;
    std::shared_ptr<ext::Loaded const> const loaded = its(navigates.extension);
    if (!loaded || !loaded->manifest.has_permission("webNavigation"))
        return;
    store->bus().post_all(navigates.extension,
        "{\"type\":\"event\",\"name\":\"webNavigation." + navigates.name + "\",\"args\":[" + navigates.details + "]}",
        [](ext::Context const& context) { return context.kind != ext::ContextKind::Content; });
}

static line::Looks looks_told(std::array<std::string, 3> const& families)
{
    css::PagePreferences const now = css::page_preferences();
    line::Looks looks;
    looks.dark = now.dark;
    looks.reduced_motion = now.reduced_motion;
    looks.medium_font_size = now.medium_font_size;
    looks.minimum_font_size = now.minimum_font_size;
    looks.sans_serif_default = now.sans_serif_default;
    looks.families_changes = now.generic_families;
    looks.families = families;
    looks.privacy_control = net::global_privacy_control();
    looks.hardware_video = media::hardware_video_decoding();
    looks.languages = net::languages();
    if (std::optional<platform::CaretBlink> const blink = platform::caret_blink()) {
        looks.caret_half_ms = blink->half_ms;
        looks.caret_timeout_ms = blink->timeout_ms;
    }
    return looks;
}

bool Browser::Impl::begins_away(Tab const& tab, Engine const& engine) const
{
    // (One whose window was opened by a page on a thread is on one too.)
    auto const here = [](std::shared_ptr<bindings::OpenerLink> const& link) { return link && bindings::opener_link_name(*link).engine == 0; };
    return pages_away && engine.kind == PageKind::Web && !here(tab.opener_link) && std::none_of(tab.opened_links.begin(), tab.opened_links.end(), here);
}

std::shared_ptr<bindings::OpenerLink> Browser::Impl::link_away(Engine const& engine, std::uint64_t number)
{
    line::Link const name { engine.number, number };
    return bindings::make_opener_link_elsewhere({ name.engine, name.number }, [this, name](bool opened) {
        each_process([&](WebProcess& process) { process.house->say(Word::LinkOver, 0, line::written(line::LinkOver { name, opened })); });
        if (opened)
            links_between.erase({ name.engine, name.number });
    });
}

bool Browser::Impl::begin_away(std::shared_ptr<Engine> const& engine, EngineSetup const& setup, Rect const& rect, loading::Desk::Of whose)
{
    std::optional<std::pair<platform::Descriptor, platform::Descriptor>> ends = platform::MessagePipe::ends();
    if (!ends)
        return false;
    line::Beginning is;
    is.number = engine->number;
    is.container = engine->container;
    if (engine->site)
        is.site = engine->site->is();
    is.began_blank = engine->began_blank;
    is.follows = engine->follows;
    is.shown = engine->shown_told;
    is.seen = engine->seen->load();
    is.rect = rect;
    is.scale = scale;
    is.looks = looks_told(generic_families_set);
    is.page = setup.page;
    is.own_pages = setup.own_pages;
    if (clock)
        is.clock = engine->told_clock = clock();
    if (!site_processes) {
        site_processes = std::make_shared<SiteProcesses>();
        port_routes = std::make_shared<PortRoutes>();
    }
    // Every page's, or where sites are kept apart its site's; that of a page
    // with no site yet is its own until it has one.
    std::string const whose_process = !engine->site || !is.site || is.site->empty() ? std::string() : SiteProcesses::called(engine->container, *is.site);
    std::shared_ptr<WebProcess> process = !engine->site ? web_process : whose_process.empty() ? nullptr : site_processes->find(whose_process);
    int const theirs = ends->second.get();
    auto const begun = [&] {
        if (!process || process->over)
            return false;
        // (A link's other side is where its page is now: nowhere, or there.)
        auto const with = [&](bindings::OpenerLink const& link, bool opened) {
            bindings::OpenerLinkName const name = bindings::opener_link_name(link);
            Tab const* const other = tab_at(name, !opened);
            return line::LinkWith { { name.engine, name.number }, !other || !other->engine || other->engine->process.lock() != process, link_state(link) };
        };
        is.opener.reset();
        is.opened.clear();
        if (setup.reached.opener_link)
            is.opener = with(*setup.reached.opener_link, true);
        for (std::shared_ptr<bindings::OpenerLink> const& link : setup.reached.opened_links)
            is.opened.push_back(with(*link, false));
        return process->house->say(Word::Begin, 0, line::written(is), { &theirs, 1 });
    };
    if (!begun()) {
        process = engine->site ? take_spare_process() : nullptr;
        bool has_one = begun(); // (which sends the page its line: once)
        if (!has_one) {
            process = start_process();
            has_one = begun();
        }
        if (!has_one) {
            std::cerr << "a page of the web has no process of its own: none could be started\n";
            return false;
        }
        if (!engine->site)
            web_process = process;
        else if (!whose_process.empty())
            site_processes->take(whose_process, process);
    }
    if (engine->site) {
        engine->site->set_first([all = site_processes, in = std::weak_ptr<WebProcess>(process), container = engine->container](std::string const& site) {
            std::shared_ptr<WebProcess> const its = in.lock();
            return !its || all->take(SiteProcesses::called(container, site), its);
        });
    }
    spare_wanted = engine->site != nullptr;
    engine->process = process;
    engine->line = std::make_shared<Line>(std::move(ends->first));
    if (!extensions_told) {
        extensions_told = std::make_shared<ExtensionsTold>();
        extensions->set_listener([told = extensions_told](ext::Store& store) { told->tell(store); });
    }
    extensions_told->tell(*extensions, engine->line);
    served.push_back(std::make_shared<Served>(*this, engine, process, std::move(whose)));
    return true;
}

void Browser::Impl::tell_looks()
{
    std::vector<std::uint8_t> const looks = line::written(looks_told(generic_families_set));
    for (std::shared_ptr<Served> const& one : served)
        one->line->say(Word::Hello, 0, looks);
}

void Browser::Impl::tell_assisted()
{
    each_process([](WebProcess& process) { process.tell_assisted(); });
}

void Browser::Impl::each_process(std::function<void(WebProcess&)> const& job) const
{
    std::set<std::shared_ptr<WebProcess>> all;
    if (web_process)
        all.insert(web_process);
    if (spare_process)
        all.insert(spare_process);
    for (std::shared_ptr<Served> const& one : served)
        all.insert(one->process);
    for (std::shared_ptr<WebProcess> const& one : all)
        job(*one);
}

void Browser::Impl::let_go_of_served()
{
    std::erase_if(served, [](std::shared_ptr<Served> const& one) { return one->ended.load(); });
    keep_spare_process();
}

std::shared_ptr<Browser::Impl::WebProcess> Browser::Impl::start_process()
{
    std::unique_ptr<platform::PageProcess> made = platform::start_page_process();
    return made ? std::make_shared<WebProcess>(++site_processes->last, port_routes, std::move(made)) : nullptr;
}

std::shared_ptr<Browser::Impl::WebProcess> Browser::Impl::take_spare_process()
{
    std::shared_ptr<WebProcess> const spare = std::exchange(spare_process, nullptr);
    // (One that was told of another card, or ended, is none.)
    return spare && !spare->over && spare->greeted == WebProcess::greeting(spare->number) ? spare : nullptr;
}

void Browser::Impl::keep_spare_process()
{
    if (!spare_wanted || spare_process)
        return;
    if (std::any_of(tabs.begin(), tabs.end(), [](Tab const& tab) { return tab.page_loading || tab.navigating || tab.left || tab.loads_sent > tab.loads_heard; }))
        return;
    spare_wanted = false;
    spare_process = start_process();
}

void Browser::Impl::end_away()
{
    // A moment for each page to hear that it goes, as one on a thread has.
    auto const until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    auto const finished = [](std::shared_ptr<Served> const& one) {
        std::lock_guard<std::mutex> const lock(one->engine->mutex);
        return one->engine->finished;
    };
    while (!std::all_of(served.begin(), served.end(), finished) && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    for (std::shared_ptr<Served> const& one : served)
        one->line->end();
    served.clear();
    spare_process.reset();
    web_process.reset();
}

void Browser::Impl::Engine::tell_away(std::vector<std::uint8_t> const* news, bool a_move, std::optional<std::pair<std::map<std::string, int>, int>> zooms)
{
    line::Turn told;
    if (news)
        told.news = *news;
    told.a_move = a_move;
    told.rect = told_rect;
    told.scale = told_scale;
    told.clock = told_clock;
    if (zooms)
        told.zooms = line::Turn::Zooms { std::move(zooms->first), zooms->second };
    line->say(Word::Turn, 0, line::written(told));
}

void Browser::Impl::Engine::leave_away(bool script) { line->say(Word::Leave, 0, line::written(line::Flag { script })); }
void Browser::Impl::Engine::end_away() { line->say(Word::End); }

void Browser::Impl::Engine::set_seen(bool is)
{
    if (seen->exchange(is) != is && line)
        line->say(Word::Seen, 0, line::written(line::Flag { is }));
}

std::optional<std::vector<std::string>> Browser::Impl::probe(std::string_view what, std::vector<std::string> with) const
{
    Tab const* const tab = pages_in_engines && !address_panel && !address_dock ? active_tab() : nullptr;
    return tab ? probe_of(*tab, what, std::move(with)) : std::nullopt;
}

std::optional<std::vector<std::string>> Browser::Impl::probe_of(Tab const& tab, std::string_view what, std::vector<std::string> with) const
{
    static bool const wanted = [] { char const* const asked = std::getenv("SASHFOLD_PAGE_PROBE"); return asked && *asked == '1'; }();
    std::shared_ptr<Engine> const engine = wanted ? tab.engine : nullptr;
    if (!engine || !engine->line)
        return std::nullopt;
    // (As call_front: one that waits for the reader comes to nothing else.)
    Line::Answered const answered = engine->line->ask(Word::Probe, 0, line::written(line::Probe { std::string(what), std::move(with) }),
        [&] { return dialogs->has_question(engine.get()) || engine->waits_for_sign_in; });
    std::optional<line::Probed> is = line::read<line::Probed>(answered.bytes);
    return answered.there && is ? std::optional(std::move(is->is)) : std::nullopt;
}

std::optional<line::Lies> Browser::Impl::probe_layout() const
{
    std::optional<std::vector<std::string>> const told = probe("layout");
    return told && !told->empty() ? line::read<line::Lies>({ told->front().begin(), told->front().end() }) : std::nullopt;
}

namespace {
bool g_split_off = false; // set before there is a second thread
}

bool Browser::Impl::pages_split_off() { return g_split_off; }

bool Browser::split_off_pages(std::vector<std::string> readable)
{
    Impl::prelude(); // (a file that its pages could not read)
    bool const system_fonts = !readable.empty();
    g_split_off = g_split_off || platform::split_off_page_starter(be_pages, std::move(readable), [system_fonts] { Impl::ready_for_pages(system_fonts); });
    return g_split_off;
}

#else

struct Browser::Impl::WebProcess { };
struct Browser::Impl::Served { };
struct Browser::Impl::ExtensionsTold { };
struct Browser::Impl::PortRoutes { };
struct Browser::Impl::SiteProcesses { };
bool Browser::Impl::move_ports(std::vector<bindings::PortEnd> const&, std::shared_ptr<WebProcess> const&, std::shared_ptr<WebProcess> const&) { return false; }
void Browser::Impl::each_process(std::function<void(WebProcess&)> const&) const { }
bool Browser::Impl::begins_away(Tab const&, Engine const&) const { return false; }
std::shared_ptr<bindings::OpenerLink> Browser::Impl::link_away(Engine const&, std::uint64_t) { return nullptr; }
bool Browser::Impl::begin_away(std::shared_ptr<Engine> const&, EngineSetup const&, Rect const&, loading::Desk::Of) { return false; }
void Browser::Impl::tell_looks() { }
void Browser::Impl::tell_assisted() { }
void Browser::Impl::let_go_of_served() { }
void Browser::Impl::end_away() { }
void Browser::Impl::Engine::tell_away(std::vector<std::uint8_t> const*, bool, std::optional<std::pair<std::map<std::string, int>, int>>) { }
void Browser::Impl::Engine::leave_away(bool) { }
void Browser::Impl::Engine::end_away() { }
void Browser::Impl::Engine::set_seen(bool is) { seen->store(is); }
std::optional<std::vector<std::string>> Browser::Impl::probe(std::string_view, std::vector<std::string>) const { return std::nullopt; }
std::optional<std::vector<std::string>> Browser::Impl::probe_of(Tab const&, std::string_view, std::vector<std::string>) const { return std::nullopt; }
std::optional<line::Lies> Browser::Impl::probe_layout() const { return std::nullopt; }
bool Browser::Impl::pages_split_off() { return false; }
bool Browser::split_off_pages(std::vector<std::string>) { return false; }

#endif

void Browser::Impl::Engine::take_said(Said now)
{
    // What the shell has not heard yet is kept: the requests in order, the
    // last the window was asked for, the bookmarks, the icon.
    for (std::size_t i = 0; i < said.requests.size(); ++i)
        now.requests.insert(now.requests.begin() + static_cast<std::ptrdiff_t>(i), std::move(said.requests[i]));
    if (now.window_request == Browser::WindowRequest::None)
        now.window_request = said.window_request;
    if (!now.bookmarks && said.bookmarks)
        now.bookmarks = std::move(said.bookmarks);
    if (!now.icon && said.icon)
        now.icon = std::move(said.icon);
    said = std::move(now);
    said_new = true;
    where.reset();
}

void Browser::Impl::Engine::take_where(Where now)
{
    if (said_new)
        static_cast<Where&>(said) = now; // not to be undone by the older word
    where = std::move(now);
}

// The process of a tab's page is gone, and the page with it: the tab says so,
// in a new one, and is loaded again when the reader asks.
void Browser::Impl::page_lost(Tab& tab)
{
    std::vector<HistoryEntry> history = history_with_pages(tab);
    PageKind const kind = tab.engine->kind.value_or(PageKind::Web);
    // (Another is started for it, and for the tabs that were in there with it.)
    if (web_process && tab.engine->process.lock() == web_process)
        web_process.reset();
    retire(tab);
    if (history.empty())
        history.push_back(blank_entry());
    tab.index = std::min(tab.index, history.size() - 1);
    HistoryEntry& entry = history[tab.index];
    if (!is_about_blank(entry.url)) {
        entry.unloaded = false;
        entry.internal = true;
        entry.error = "This page stopped working";
        set_document(entry, internal_page(entry.error, "<h1>This page stopped working</h1><div class=box><p>Something went wrong while the page was running.</p><p class=url>"
                + html_escape(entry.url.serialize()) + "</p></div><p class=muted>Use the reload button or F5 to load it again.</p>"));
    }
    tab.history = std::move(history);
    tab.navigating.reset();
    tab.loads_heard = tab.loads_sent;
    tab.status = "This page stopped working";
    tab.engine = make_engine(tab, room_of(tab), kind);
    tell_page(tab, news::Act { news::Act::What::ShowKept });
    if (&tab == active_tab())
        sync_address();
    dirty.mark();
}

}
