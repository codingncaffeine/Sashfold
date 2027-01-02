#include "ui/BrowserImpl.h"

// The window's side of the pages that have a process of their own: each page's
// line is read by a thread, which puts what the page says where the window
// looks for it and has the page's questions answered.

#if defined(__linux__)

#include "ui/DatabasesDoor.h"
#include "ui/PageLine.h"

#include "gpu/MadePictures.h"
#include "platform/HeldFile.h"
#include "platform/SharedMemory.h"

#endif

#include "ui/PageLineWords.h"

namespace sashfold::ui {

#if defined(__linux__)

using line::Line;
using line::Word;

struct Browser::Impl::WebProcess {
    std::shared_ptr<platform::PageProcess> process;
    std::shared_ptr<Line> house;
    std::shared_ptr<gpu::MadePictures> made = std::make_shared<gpu::MadePictures>(gpu::made_pictures());
    std::atomic<bool> over { false };
    std::thread hears;

    explicit WebProcess(std::unique_ptr<platform::PageProcess> its)
        : process(std::move(its))
        , house(std::make_shared<Line>(std::shared_ptr<platform::MessagePipe>(process, &process->pipe())))
        , hears([this] {
            while (std::optional<line::Message> const heard = house->next())
                hear(*heard);
            over = true;
        })
    {
        line::Greeting greeting;
        greeting.system_fonts = text::FontManager::instance().system_fonts();
        greeting.memory_ceiling = platform::MemoryWatch::ceiling();
        if (std::optional<gpu::DeviceIdentity> const device = gpu::made_pictures()->device(); device && gpu::raster::page_painter())
            greeting.paints = line::Greeting::One { *device };
        if (std::optional<gpu::DeviceIdentity> const device = gpu::shared_picture_taker())
            greeting.takes = line::Greeting::One { *device };
        house->say(Word::Hello, 0, line::written(greeting));
    }
    ~WebProcess()
    {
        house->end();
        hears.join();
    }
    WebProcess(WebProcess const&) = delete;
    WebProcess& operator=(WebProcess const&) = delete;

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

// One page's line, from the window's end. It answers for as long as the page
// or a worker of it holds the other.
struct Browser::Impl::Served {
    Impl& shell;
    std::shared_ptr<Engine> const engine;
    std::shared_ptr<Line> const line;
    std::shared_ptr<WebProcess> const process;
    std::shared_ptr<loading::Desk> const desk;
    std::shared_ptr<SecurityKeyRequests> const keys;
    std::shared_ptr<PageDialogs> const dialogs;
    PictureReader reader;
    std::atomic<bool> over { false };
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

    line::Strands strands { 4 };
    std::thread hears;

    Served(Impl& its_shell, std::shared_ptr<Engine> its, std::shared_ptr<WebProcess> in, loading::Desk::Of whose)
        : shell(its_shell)
        , engine(std::move(its))
        , line(engine->line)
        , process(std::move(in))
        , desk(std::make_shared<loading::Desk>(shell.loader, shell.errands, std::move(whose),
              [to = line](std::vector<std::uint8_t> bytes) { to->say(Word::ToLoader, 0, bytes); }))
        , keys(shell.security_keys)
        , dialogs(shell.dialogs)
        , reader([to = line](std::uint64_t number) { to->say(Word::LetGo, number); }, process->made)
    {
        engine->capture->tell([to = line](std::vector<std::uint8_t> bytes) { to->say(Word::ToCapture, 0, bytes); });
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
            std::lock_guard<std::mutex> const lock(mutex);
            files.clear();
            sessions.clear();
            sounds.clear();
        }
        {
            std::lock_guard<std::mutex> const lock(engine->mutex);
            engine->lost = !engine->finished && !engine->stopping;
            engine->finished = true;
            engine->waits_for_sign_in = false;
        }
        over = true;
        wake();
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
        case Word::Loader: desk->hear(message.bytes); break;
        case Word::LoaderOver: desk->close(); break;
        default: break;
        }
    }
};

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
    // (What an extension does in a page, an assistive tool's view of it, and
    // the windows that pages open and are opened by, do not cross yet.)
    if (!pages_away || engine.kind != PageKind::Web || tab.opener_link || !tab.opened_links.empty() || platform::accessibility_wanted())
        return false;
    std::vector<ext::Installed> const installed = extensions->list();
    return std::none_of(installed.begin(), installed.end(), [](ext::Installed const& one) { return one.enabled; });
}

bool Browser::Impl::begin_away(std::shared_ptr<Engine> const& engine, EngineSetup const& setup, Rect const& rect, loading::Desk::Of whose)
{
    std::optional<std::pair<platform::Descriptor, platform::Descriptor>> ends = platform::MessagePipe::ends();
    if (!ends)
        return false;
    line::Beginning is;
    is.number = engine->number;
    is.container = engine->container;
    is.began_blank = engine->began_blank;
    is.shown = engine->shown_told;
    is.seen = engine->seen->load();
    is.rect = rect;
    is.scale = scale;
    is.looks = looks_told(generic_families_set);
    is.page = setup.page;
    is.own_pages = setup.own_pages;
    if (clock)
        is.clock = engine->told_clock = clock();
    int const theirs = ends->second.get();
    std::vector<std::uint8_t> const beginning = line::written(is);
    auto const begun = [&] { return web_process && !web_process->over && web_process->house->say(Word::Begin, 0, beginning, { &theirs, 1 }); };
    if (!begun()) {
        std::unique_ptr<platform::PageProcess> made = platform::start_page_process();
        web_process = made ? std::make_shared<WebProcess>(std::move(made)) : nullptr;
        if (!begun()) {
            std::cerr << "a page of the web has no process of its own: none could be started\n";
            return false;
        }
    }
    engine->process = web_process;
    engine->line = std::make_shared<Line>(std::move(ends->first));
    served.push_back(std::make_shared<Served>(*this, engine, web_process, std::move(whose)));
    return true;
}

void Browser::Impl::tell_looks()
{
    std::vector<std::uint8_t> const looks = line::written(looks_told(generic_families_set));
    for (std::shared_ptr<Served> const& one : served)
        one->line->say(Word::Hello, 0, looks);
}

void Browser::Impl::let_go_of_served()
{
    std::erase_if(served, [](std::shared_ptr<Served> const& one) { return one->over.load(); });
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
    static bool const wanted = [] { char const* const asked = std::getenv("SASHFOLD_PAGE_PROBE"); return asked && *asked == '1'; }();
    Tab const* const tab = wanted && pages_in_engines && !address_panel && !address_dock ? active_tab() : nullptr;
    std::shared_ptr<Engine> const engine = tab ? tab->engine : nullptr;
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

bool Browser::split_off_pages(std::vector<std::string> readable) { return platform::split_off_page_starter(be_pages, std::move(readable)); }

#else

struct Browser::Impl::WebProcess { };
struct Browser::Impl::Served { };
bool Browser::Impl::begins_away(Tab const&, Engine const&) const { return false; }
bool Browser::Impl::begin_away(std::shared_ptr<Engine> const&, EngineSetup const&, Rect const&, loading::Desk::Of) { return false; }
void Browser::Impl::tell_looks() { }
void Browser::Impl::let_go_of_served() { }
void Browser::Impl::end_away() { }
void Browser::Impl::Engine::tell_away(std::vector<std::uint8_t> const*, bool, std::optional<std::pair<std::map<std::string, int>, int>>) { }
void Browser::Impl::Engine::leave_away(bool) { }
void Browser::Impl::Engine::end_away() { }
void Browser::Impl::Engine::set_seen(bool is) { seen->store(is); }
std::optional<std::vector<std::string>> Browser::Impl::probe(std::string_view, std::vector<std::string>) const { return std::nullopt; }
std::optional<line::Lies> Browser::Impl::probe_layout() const { return std::nullopt; }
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
