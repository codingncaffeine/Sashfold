#include "ui/BrowserImpl.h"

// The pages' side of a process of their own: what it does from its start to
// its end, and what its pages have in place of the window's shell
// (ui/PageAway.h). One process holds every page of the web; each has a line
// to the window, and the process has one for itself.

#if defined(__linux__)

#include "ui/DatabasesDoor.h"
#include "ui/PageAway.h"
#include "ui/PageLine.h"
#include "ui/PageLineWords.h"

#include "a11y/Copy.h"
#include "ext/Mirror.h"
#include "gpu/MadePictures.h"
#include "gpu/YuvPicture.h"
#include "platform/Accessibility.h"
#include "platform/HeldFile.h"
#include "platform/SharedMemory.h"

#ifdef SASHFOLD_VULKAN
#include "gpu/raster/VulkanPagePainter.h"
#endif

namespace sashfold::ui {

using line::Line;
using line::Word;

namespace {

std::span<std::uint8_t const> bytes_of(std::string_view text) { return { reinterpret_cast<std::uint8_t const*>(text.data()), text.size() }; }

// What a page's line serves. The line ends with the last that holds this: the
// page, its loader, or a worker that goes on after it.
struct Core {
    explicit Core(std::shared_ptr<Line> its)
        : line(std::move(its))
    {
    }
    ~Core() { line->end(); }
    Core(Core const&) = delete;
    Core& operator=(Core const&) = delete;

    std::shared_ptr<Line> const line;
    std::atomic<std::uint64_t> last { 0 }; // connections, sessions, dialogs and ceremonies

    using Hears = std::function<void(std::vector<std::uint8_t>)>;
    std::mutex mutex;
    std::weak_ptr<loading::AskingLoader> loader;
    Hears capture;
    std::map<std::uint64_t, Hears> sessions;
    std::map<std::uint64_t, std::function<void(auth::Outcome)>> ceremonies;
};

class FilesAway final : public files::Door {
public:
    FilesAway(std::shared_ptr<Core> core, std::string_view origin)
        : m_core(std::move(core))
        , m_number(++m_core->last)
    {
        m_core->line->ask(Word::OpenFiles, m_number, bytes_of(origin));
    }
    ~FilesAway() override { m_core->line->say(Word::FilesOver, m_number); }
    FilesAway(FilesAway const&) = delete;
    FilesAway& operator=(FilesAway const&) = delete;
    files::Answered answer(std::vector<std::uint8_t> const& question) override
    {
        Line::Answered answered = m_core->line->ask(Word::AskFiles, m_number, question);
        files::Answered is { std::move(answered.bytes) };
        if (!answered.files.empty())
            is.file = platform::HeldFile::adopt(answered.files.front().release());
        return is;
    }

private:
    std::shared_ptr<Core> const m_core;
    std::uint64_t const m_number;
};

class DatabaseAway final : public databases::Door {
public:
    DatabaseAway(std::shared_ptr<Core> core, std::string const& origin, Core::Hears tell)
        : m_core(std::move(core))
        , m_number(++m_core->last)
    {
        {
            std::lock_guard<std::mutex> const lock(m_core->mutex);
            m_core->sessions[m_number] = std::move(tell);
        }
        m_core->line->ask(Word::OpenDatabase, m_number, bytes_of(origin));
    }
    ~DatabaseAway() override
    {
        m_core->line->say(Word::DatabaseOver, m_number);
        std::lock_guard<std::mutex> const lock(m_core->mutex);
        m_core->sessions.erase(m_number);
    }
    DatabaseAway(DatabaseAway const&) = delete;
    DatabaseAway& operator=(DatabaseAway const&) = delete;
    std::vector<std::uint8_t> answer(std::vector<std::uint8_t> const& question) override
    {
        return m_core->line->ask(Word::AskDatabase, m_number, question).bytes;
    }

private:
    std::shared_ptr<Core> const m_core;
    std::uint64_t const m_number;
};

class CaptureAway final : public capture::Door {
public:
    explicit CaptureAway(std::shared_ptr<Core> core)
        : m_core(std::move(core))
    {
    }
    void tell(std::function<void(std::vector<std::uint8_t>)> tell) override
    {
        std::lock_guard<std::mutex> const lock(m_core->mutex);
        m_core->capture = std::move(tell);
    }
    capture::Answered answer(std::vector<std::uint8_t> const& question) override
    {
        Line::Answered answered = m_core->line->ask(Word::AskCapture, 0, question);
        std::optional<line::WithBlock> is = line::read<line::WithBlock>(answered.bytes);
        if (!is)
            return {};
        capture::Answered out { std::move(is->bytes), nullptr };
        if (!answered.files.empty())
            out.block = platform::SharedBlock::take(answered.files.front().release(), static_cast<std::size_t>(is->block));
        return out;
    }

private:
    std::shared_ptr<Core> const m_core;
};

class GivenAway final : public chosen::Opener {
public:
    explicit GivenAway(std::shared_ptr<Core> core)
        : m_core(std::move(core))
    {
    }
    platform::FileAtHand::Opening open(std::uint64_t number, platform::FileAtHand::As as) const override
    {
        Line::Answered answered = m_core->line->ask(Word::OpenGiven, number, line::written(line::Flag { as == platform::FileAtHand::As::ItIsNow }));
        platform::FileAtHand::Opening opening;
        std::optional<line::Flag> const gone = line::read<line::Flag>(answered.bytes);
        opening.gone = gone && gone->is;
        if (!answered.files.empty())
            opening.file = platform::HeldFile::adopt(answered.files.front().release());
        return opening;
    }

private:
    std::shared_ptr<Core> const m_core;
};

// The speakers, which only the window reaches. Every question is answered with
// all there is to say of the device.
class SoundAway final : public platform::AudioDevice {
public:
    SoundAway(std::shared_ptr<Core> core, std::uint64_t number, platform::AudioFormat const& format)
        : AudioDevice(format)
        , m_core(std::move(core))
        , m_number(number)
    {
    }
    ~SoundAway() override { m_core->line->say(Word::SoundOver, m_number); }
    std::size_t write(std::span<float const> interleaved) override
    {
        line::Sound sound;
        sound.what = line::Sound::What::Write;
        auto const* const at = reinterpret_cast<std::uint8_t const*>(interleaved.data());
        sound.samples.assign(at, at + interleaved.size_bytes());
        return static_cast<std::size_t>(ask(sound).took);
    }
    std::size_t writable_frames() const override { return static_cast<std::size_t>(ask({}).room); }
    platform::AudioClock clock() const override
    {
        line::SoundIs const is = ask({});
        return { is.written, is.played, is.latency, is.timed };
    }
    void set_paused(bool paused) override { say(line::Sound::What::Pause, paused ? 1 : 0); }
    void set_volume(double volume) override { say(line::Sound::What::Volume, volume); }
    void flush() override { say(line::Sound::What::Flush, 0); }
    bool ok() const override { return ask({}).ok; }

private:
    line::SoundIs ask(line::Sound const& sound) const
    {
        return line::read<line::SoundIs>(m_core->line->ask(Word::AskSound, m_number, line::written(sound)).bytes).value_or(line::SoundIs {});
    }
    void say(line::Sound::What what, double value) { m_core->line->say(Word::AskSound, m_number, line::written(line::Sound { what, value, {} })); }
    std::shared_ptr<Core> const m_core;
    std::uint64_t const m_number;
};

// The windows that pages here opened, with the pages that opened them: both are
// in this process, and hold the link itself.
struct LinksHere {
    std::mutex mutex;
    std::map<bindings::OpenerLinkName, std::shared_ptr<bindings::OpenerLink>> of;

    std::shared_ptr<bindings::OpenerLink> find(line::Link const& name)
    {
        std::lock_guard<std::mutex> const lock(mutex);
        auto const found = of.find({ name.engine, name.number });
        return found == of.end() ? nullptr : found->second;
    }
    // The one a page begins with, whose windows may have been in another
    // process until now.
    std::shared_ptr<bindings::OpenerLink> have(line::LinkWith const& with)
    {
        std::lock_guard<std::mutex> const lock(mutex);
        std::shared_ptr<bindings::OpenerLink>& link = of[{ with.is.engine, with.is.number }];
        if (!link) {
            bindings::OpenerLinkState state = with.state;
            state.name = { with.is.engine, with.is.number };
            link = bindings::make_opener_link_as(state);
        }
        bindings::opener_link_cut(*link, with.state.severed, with.state.disowned);
        return link;
    }
    void over(line::LinkOver const& is)
    {
        std::shared_ptr<bindings::OpenerLink> const link = find(is.of);
        if (!link)
            return;
        if (!is.opened)
            return bindings::opener_window_closed(*link); // (the window it opened may show other pages yet)
        bindings::opened_window_closed(*link);
        std::lock_guard<std::mutex> const lock(mutex);
        of.erase({ is.of.engine, is.of.number });
    }
};

LinksHere& links_here()
{
    static LinksHere& links = *new LinksHere; // (as all that is the process's: never let go)
    return links;
}

class OverLine final : public PageAway {
public:
    explicit OverLine(std::shared_ptr<Core> core)
        : m_core(std::move(core))
    {
    }

    void offers_link(bindings::OpenerLinkName name, std::shared_ptr<bindings::OpenerLink> link) override
    {
        LinksHere& links = links_here();
        std::lock_guard<std::mutex> const lock(links.mutex);
        links.of[name] = std::move(link);
    }

    std::vector<std::uint8_t> profile(std::vector<std::uint8_t> const& question) override { return m_core->line->ask(Word::AskProfile, 0, question).bytes; }
    std::shared_ptr<files::Door> files(std::string_view origin) override { return std::make_shared<FilesAway>(m_core, origin); }
    std::shared_ptr<idb::Databases> databases(std::string_view origin) override
    {
        return databases::asking_databases([core = m_core, origin = std::string(origin)](Core::Hears tell) -> std::unique_ptr<databases::Door> {
            return std::make_unique<DatabaseAway>(core, origin, std::move(tell));
        });
    }
    std::shared_ptr<capture::Door> capture() override { return std::make_shared<CaptureAway>(m_core); }
    std::shared_ptr<chosen::Opener const> given() override { return std::make_shared<GivenAway>(m_core); }
    PageDialogAnswer ask_reader(PageDialog const& dialog, std::function<bool()> const& ended) override
    {
        std::uint64_t const number = ++m_core->last;
        Line::Answered const answered = m_core->line->ask(Word::AskReader, number, line::written(line::Dialog { dialog }), ended);
        if (!answered.there)
            m_core->line->say(Word::DialogOver, number);
        std::optional<line::DialogAnswer> answer = line::read<line::DialogAnswer>(answered.bytes);
        return answer ? std::move(answer->is) : PageDialogAnswer {};
    }
    std::uint64_t start_key(bindings::HostHooks::SecurityKeyAsk const& ask, auth::Request const& request, std::function<void(auth::Outcome)> done) override
    {
        std::uint64_t const number = ++m_core->last;
        {
            std::lock_guard<std::mutex> const lock(m_core->mutex);
            m_core->ceremonies[number] = std::move(done);
        }
        m_core->line->say(Word::AskKey, number, line::written(line::Key { ask.site, ask.origin, ask.cross_origin, request }));
        return number;
    }
    void cancel_key(std::uint64_t id, bool by_page) override { m_core->line->say(Word::KeyOver, id, line::written(line::Flag { by_page })); }

    std::unique_ptr<platform::AudioDevice> open_audio(platform::AudioFormat const& format, std::string& error) override
    {
        std::uint64_t const number = ++m_core->last;
        line::SoundIs is = line::read<line::SoundIs>(m_core->line->ask(Word::OpenSound, number, line::written(line::SoundFormat { format.rate, format.channels })).bytes)
                               .value_or(line::SoundIs {});
        if (!is.ok) {
            error = std::move(is.error);
            return nullptr;
        }
        return std::make_unique<SoundAway>(m_core, number, format);
    }

    void extension_joins(ext::Context const& context) override
    {
        m_core->line->say(Word::JoinExtension, context.id,
            line::written(line::Member { context.extension, context.kind != ext::ContextKind::Content, context.frame, context.url, context.origin,
                context.document, context.user_script }));
    }
    void extension_named(std::uint64_t member, std::string document, std::string origin) override
    {
        m_core->line->say(Word::NameExtension, member, line::written(line::Named { std::move(document), std::move(origin) }));
    }
    void extension_leaves(std::uint64_t member) override { m_core->line->say(Word::LeaveExtension, member); }
    ext::ApiAnswer extension_calls(std::uint64_t member, std::string_view method, std::string_view arguments) override
    {
        std::optional<line::CallIs> is = line::read<line::CallIs>(
            m_core->line->ask(Word::AskExtension, member, line::written(line::Call { std::string(method), std::string(arguments) })).bytes);
        ext::ApiAnswer answer;
        if (is)
            answer = { std::move(is->json), std::move(is->error), is->pending };
        else
            answer.error = "The extension is no longer running here.";
        return answer;
    }
    void extension_reply(line::Reply const& reply) override { m_core->line->say(Word::ExtensionReply, 0, line::written(reply)); }
    void extension_shows(line::Shows const& shows) override { m_core->line->say(Word::ExtensionShows, 0, line::written(shows)); }
    void extension_navigates(line::Navigates const& navigates) override { m_core->line->say(Word::ExtensionNavigates, 0, line::written(navigates)); }
    void extension_page_begins() override { m_core->line->say(Word::ExtensionPageBegins); }
    line::Rows extension_rows(asks::MenuPlace const& place) override
    {
        return line::read<line::Rows>(m_core->line->ask(Word::AskExtensionRows, 0, line::written(place)).bytes).value_or(line::Rows {});
    }

    void said(std::vector<std::uint8_t> const& bytes) override { m_core->line->say(Word::Said, 0, bytes); }
    void where(std::vector<std::uint8_t> const& bytes) override { m_core->line->say(Word::Where, 0, bytes); }
    void drawn(SaidDrawn const& said, bool whole) override
    {
        line::Drawn is;
        is.whole = whole;
        is.bytes = said.bytes;
        std::vector<int> files;
        for (SentAlong const& one : said.along) {
            auto const* const block = std::get_if<std::shared_ptr<platform::SharedBlock>>(&one);
            if (!block || !*block || (*block)->descriptor() < 0) {
                std::cerr << "a page's picture is in no memory the window could have\n";
                return;
            }
            is.blocks.push_back((*block)->bytes().size());
            files.push_back((*block)->descriptor());
        }
        m_core->line->say(Word::Drawn, 0, line::written(is), files);
    }
    void fullscreen(bool entered) override { m_core->line->say(Word::Fullscreen, 0, line::written(line::Flag { entered })); }
    void waits_for_sign_in(bool waits) override { m_core->line->say(Word::WaitsForSignIn, 0, line::written(line::Flag { waits })); }
    void ended() override { m_core->line->say(Word::Ended); }

private:
    std::shared_ptr<Core> const m_core;
};

// The files of the extensions' packages that pages here have read: each is asked
// for once, but for those of a developer's folder, which change as they are.
class PackageFiles {
public:
    std::optional<std::vector<std::uint8_t>> read(Line& line, ext::Installed const& whose, std::string const& path)
    {
        if (!whose.unpacked()) {
            std::lock_guard<std::mutex> const lock(m_mutex);
            Package& package = m_packages[whose.id];
            if (package.revision != whose.revision || package.version != whose.version)
                package = { whose.revision, whose.version, {} };
            if (auto const found = package.files.find(path); found != package.files.end())
                return found->second;
        }
        Line::Answered const answered = line.ask(Word::AskExtensionFile, 0, line::written(line::File { whose.id, path }));
        std::optional<line::FileIs> is = line::read<line::FileIs>(answered.bytes);
        if (!is)
            return std::nullopt;
        if (!whose.unpacked()) {
            std::lock_guard<std::mutex> const lock(m_mutex);
            if (Package& package = m_packages[whose.id]; package.revision == whose.revision && package.version == whose.version)
                package.files.insert_or_assign(path, is->bytes);
        }
        return std::move(is->bytes);
    }

private:
    struct Package {
        std::uint64_t revision = 0;
        std::string version;
        std::map<std::string, std::optional<std::vector<std::uint8_t>>> files;
    };
    std::mutex m_mutex;
    std::map<std::string, Package> m_packages;
};

void use_looks(line::Looks const& looks)
{
    static std::mutex mutex;
    static std::array<std::string, 3> families;
    std::lock_guard<std::mutex> const lock(mutex);
    if (looks.families != families) {
        families = looks.families;
        text::FontManager::instance().set_generic_families(families[0], families[1], families[2]);
    }
    css::PagePreferences wanted;
    wanted.dark = looks.dark;
    wanted.reduced_motion = looks.reduced_motion;
    wanted.medium_font_size = looks.medium_font_size;
    wanted.minimum_font_size = looks.minimum_font_size;
    wanted.sans_serif_default = looks.sans_serif_default;
    wanted.generic_families = looks.families_changes;
    css::set_page_preferences(wanted);
    net::set_global_privacy_control(looks.privacy_control);
    net::set_languages(looks.languages);
    media::set_hardware_video_decoding(looks.hardware_video);
    platform::set_caret_blink(looks.caret_half_ms < 0 ? std::nullopt : std::optional(platform::CaretBlink { looks.caret_half_ms, looks.caret_timeout_ms }));
}

}

namespace {

// The time where a script moves the clock; milliseconds.
std::atomic<double>& scripted_clock()
{
    static std::atomic<double> ms { 0 };
    return ms;
}

// A document being printed: the dialog and the printer are the window's.
class PrintAway final : public platform::PrintRequest {
public:
    PrintAway(std::shared_ptr<Line> house, std::uint64_t number)
        : m_house(std::move(house))
        , m_number(number)
    {
    }
    Outcome outcome() const override
    {
        return line::read<line::JobIs>(m_house->ask(Word::AskPrinted, m_number).bytes).value_or(line::JobIs {}).is;
    }

private:
    std::shared_ptr<Line> const m_house;
    std::uint64_t const m_number;
};

// What the whole process asks the window: memory to paint in, a printer.
void ask_over(std::shared_ptr<Line> const& house)
{
    gpu::made_pictures()->ask_elsewhere(
        [house](gpu::MadePictures::Kind kind, gpu::DeviceIdentity const& device, int width, int height, gpu::SharedPlanes::Plane& into) -> std::uint64_t {
            Line::Answered answered = house->ask(Word::AskPicture, 0, line::written(line::Picture { kind, device, width, height }));
            std::optional<line::PictureMade> const is = line::read<line::PictureMade>(answered.bytes);
            if (!is || is->number == 0 || answered.files.empty())
                return 0;
            into = { answered.files.front().release(), is->allocation_size, is->memory_type, is->width, is->height };
            return is->number;
        },
        [house](std::uint64_t number) { house->say(Word::PictureDone, number); });
    set_pdf_printer([house, last = std::make_shared<std::atomic<std::uint64_t>>(0)](platform::PrintJob job) -> std::unique_ptr<platform::PrintRequest> {
        std::uint64_t const number = ++*last;
        std::optional<line::Flag> const begun
            = line::read<line::Flag>(house->ask(Word::Print, number, line::written(line::Job { std::move(job.title), std::move(job.pdf) })).bytes);
        return begun && begun->is ? std::make_unique<PrintAway>(house, number) : nullptr;
    });
}

// What the system's assistive tools are to have of this process's pages: the
// window has the bridge to them, and is told of every document what changes.
// That is worked out on a thread of its own, from what the pages publish, and
// never while one of them waits.
class AccessibilityAway final : public platform::Accessibility {
public:
    // (As long as the process: see PagesHere.)
    AccessibilityAway()
    {
        std::thread([this] { run(); }).detach();
    }

    void begins(std::uint64_t page, std::weak_ptr<Core> core)
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        std::erase_if(m_pages, [](auto const& one) { return one.second.expired(); });
        m_pages[page] = std::move(core);
    }
    void set_wanted(bool is) { m_wanted = is; }

    bool wanted() const override { return m_wanted; }
    void add_document(std::shared_ptr<platform::AccessibleDocument> document) override
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        auto const page = m_pages.find(document->page);
        if (page == m_pages.end())
            return;
        auto one = std::make_shared<Doc>();
        one->link = std::move(document);
        one->core = page->second;
        one->number = ++m_last;
        m_docs.push_back(std::move(one));
        m_news = true;
        m_wake.notify_one();
    }
    void remove_document(std::shared_ptr<platform::AccessibleDocument> const& document) override
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        for (std::shared_ptr<Doc> const& one : m_docs) {
            if (one->link == document)
                one->over = true;
        }
        m_news = true;
        m_wake.notify_one();
    }
    void wake() override
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        m_news = true;
        m_wake.notify_one();
    }
    void set_window(platform::WindowState) override { } // (the window's own)
    std::vector<platform::WindowAction> take_window_actions() override { return {}; }
    void wake_window() override { }

    void ask(Core const& core, std::uint64_t number, line::TreeQuestion asked)
    {
        std::shared_ptr<platform::AccessibleDocument> link;
        std::weak_ptr<Core> of;
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            for (std::shared_ptr<Doc> const& one : m_docs) {
                if (one->number == number && one->core.lock().get() == &core) {
                    link = one->link;
                    of = one->core;
                }
            }
        }
        if (link)
            link->bridge->ask(std::move(asked.is), [of, number, question = asked.number](a11y::Reply reply) {
                if (std::shared_ptr<Core> const its = of.lock())
                    its->line->say(Word::TreeReply, number, line::written(line::TreeReply { question, std::move(reply) }));
            });
    }

private:
    struct Doc {
        std::shared_ptr<platform::AccessibleDocument> link;
        std::weak_ptr<Core> core;
        std::uint64_t number = 0;
        bool over = false; // with m_mutex held
        // The thread's own:
        a11y::Teller teller;
        std::optional<platform::AccessibleDocument::View> told;
    };

    void run()
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        for (;;) {
            m_wake.wait(lock, [this] { return m_news; });
            m_news = false;
            std::vector<std::shared_ptr<Doc>> const all = m_docs;
            std::vector<std::shared_ptr<Doc>> gone;
            for (std::shared_ptr<Doc> const& one : all) {
                if (one->over)
                    gone.push_back(one);
            }
            std::erase_if(m_docs, [](std::shared_ptr<Doc> const& one) { return one->over; });
            lock.unlock();
            for (std::shared_ptr<Doc> const& one : all) {
                if (std::find(gone.begin(), gone.end(), one) == gone.end())
                    tell(*one);
            }
            for (std::shared_ptr<Doc> const& one : gone) {
                if (std::shared_ptr<Core> const core = one->told ? one->core.lock() : nullptr)
                    core->line->say(Word::TreeOver, one->number);
            }
            lock.lock();
        }
    }
    static void tell(Doc& doc)
    {
        std::shared_ptr<Core> const core = doc.core.lock();
        if (!core)
            return;
        std::optional<a11y::Change> const news = doc.teller.news(*doc.link->bridge);
        platform::AccessibleDocument::View view = doc.link->view();
        if (!news && (doc.told == view || !doc.told))
            return; // (it is not shown before there is a tree)
        line::TreeIs is;
        if (news)
            is.change = a11y::encode(*news);
        is.scroll_x = view.scroll_x;
        is.scroll_y = view.scroll_y;
        is.shown = view.shown;
        is.loading = view.loading;
        is.url = view.url;
        is.mime_type = view.mime_type;
        is.title = view.title;
        doc.told = std::move(view);
        core->line->say(Word::Tree, doc.number, line::written(is));
    }

    std::atomic<bool> m_wanted { false };
    std::mutex m_mutex;
    std::condition_variable m_wake;
    bool m_news = false;
    std::uint64_t m_last = 0;
    std::map<std::uint64_t, std::weak_ptr<Core>> m_pages;
    std::vector<std::shared_ptr<Doc>> m_docs;
};

// What the window tells the process before its first page. The card is opened
// beside that page: until it is there, pages are painted by the processor, as
// they are where there is none.
void hear_greeting(line::Greeting const& greeting)
{
    text::FontManager::instance().set_system_fonts(greeting.system_fonts);
    platform::MemoryWatch::start(static_cast<std::size_t>(greeting.memory_ceiling));
    if (greeting.takes)
        gpu::set_shared_picture_taker(greeting.takes->is);
#ifdef SASHFOLD_VULKAN
    if (!greeting.paints || gpu::raster::page_painter())
        return;
    std::thread([is = greeting.paints->is] {
        gpu::vulkan::DeviceWish wish;
        wish.same_as = is;
        wish.software_too = true;
        wish.exports = true;
        std::string error;
        std::shared_ptr<gpu::vulkan::Device const> const device = gpu::vulkan::Device::open(wish, error);
        std::shared_ptr<gpu::raster::PagePainter> painter = device ? gpu::raster::make_page_painter_apart(device, error) : nullptr;
        if (painter)
            gpu::raster::set_page_painter(std::move(painter));
        else
            std::cerr << "pages are painted by the processor: " << error << "\n";
    }).detach();
#endif
}

}

// All of it lives as long as the process, which ends without putting anything
// away: what has to be kept is the window's.
struct Browser::Impl::PagesHere {
    std::shared_ptr<PageWakes> wakes = std::make_shared<PageWakes>();
    std::shared_ptr<std::atomic<std::uint64_t>> moving_frames = std::make_shared<std::atomic<std::uint64_t>>(0);
    bindings::WorkerThreads worker_threads;
    // What the window tells a page of its asks is heard here and not on the
    // thread that reads the line: the page's own code answers some of it, and
    // may ask something itself.
    line::Strands strands { 4 };
    std::shared_ptr<PackageFiles> const package_files = std::make_shared<PackageFiles>();
    AccessibilityAway* const accessibility = new AccessibilityAway;

    PagesHere()
    {
        platform::set_accessibility(accessibility);
        worker_threads.set_wake([its = wakes] { poke_all(*its); });
    }

    static void poke_all(PageWakes& wakes)
    {
        std::lock_guard<std::mutex> const lock(wakes.mutex);
        for (std::weak_ptr<Engine> const& listed : wakes.engines) {
            if (std::shared_ptr<Engine> const engine = listed.lock())
                poke(*engine);
        }
    }

    // A tool has come, or the last has gone: each page sees to it at its
    // next turn, which is now.
    void assisted(bool is)
    {
        accessibility->set_wanted(is);
        poke_all(*wakes);
    }

    static void poke(Engine& engine)
    {
        {
            std::lock_guard<std::mutex> const lock(engine.mutex);
            engine.poked = true;
        }
        engine.wake.notify_one();
    }

    void begin(line::Message message)
    {
        std::optional<line::Beginning> is = line::read<line::Beginning>(message.bytes);
        if (!is || message.files.size() != 1) {
            std::cerr << "a page that was to begin could not be read (" << message.bytes.size() << " bytes)\n";
            return;
        }
        use_looks(is->looks);
        auto const its = std::make_shared<Line>(std::move(message.files.front()));
        auto core = std::make_shared<Core>(its);
        auto const engine = std::make_shared<Engine>();
        engine->kind = PageKind::Web;
        engine->number = is->number;
        engine->container = std::move(is->container);
        if (is->site)
            engine->site = std::make_shared<loading::PageSite>(std::move(*is->site));
        engine->began_blank = is->began_blank;
        engine->follows = is->follows;
        engine->shown_told = is->shown;
        engine->seen->store(is->seen);
        engine->threaded = true;
        engine->told_rect = is->rect;
        engine->told_scale = is->scale;
        engine->away = std::make_shared<OverLine>(core);
        accessibility->begins(engine->number, core);

        EngineSetup setup;
        setup.page = std::move(is->page);
        setup.own_pages = std::move(is->own_pages);
        auto const asking = std::make_shared<loading::AskingLoader>([core](std::vector<std::uint8_t> bytes) { core->line->say(Word::Loader, 0, bytes); }, nullptr,
            [weak = std::weak_ptr<Engine>(engine)] {
                if (std::shared_ptr<Engine> const waiting = weak.lock())
                    poke(*waiting);
            },
            [core] { core->line->say(Word::LoaderOver); });
        core->loader = asking;
        setup.reached.loader = asking;
        if (is->clock) {
            scripted_clock().store(*is->clock);
            engine->told_clock = is->clock;
            setup.reached.clock = [] { return scripted_clock().load(); };
        }
        if (is->opener) {
            setup.reached.opener_link = links_here().have(*is->opener);
            bindings::opener_link_side_is(*setup.reached.opener_link, false, is->opener->away);
        }
        for (line::LinkWith const& with : is->opened) {
            setup.reached.opened_links.push_back(links_here().have(with));
            bindings::opener_link_side_is(*setup.reached.opened_links.back(), true, with.away);
        }
        setup.reached.moving_frames = moving_frames;
        setup.reached.worker_threads = &worker_threads;
        setup.reached.site_rules = std::make_shared<SiteRules>();
        auto const store = std::make_shared<ext::Store>();
        setup.reached.extensions = store;
        {
            std::lock_guard<std::mutex> const lock(wakes->mutex);
            std::erase_if(wakes->engines, [](std::weak_ptr<Engine> const& listed) { return listed.expired(); });
            wakes->engines.push_back(engine);
        }
        std::thread([this, its, engine, store, core = std::weak_ptr<Core>(core), setup = std::make_shared<EngineSetup>(std::move(setup))]() mutable {
            // (What extensions there are is the first it hears: their scripts
            // run in the first page already.)
            if (std::optional<line::Message> const first = its->next(); !first || first->word != Word::Extensions || !hear_extensions(*store, core, first->bytes))
                std::cerr << "what extensions there are did not reach a page\n";
            platform::ScriptThread page([engine, setup = std::move(setup)] {
                run_engine(engine, std::move(*setup));
                setup->reached = {};
                engine->away->ended();
                engine->away.reset(); // what workers still hold of it keeps the line
            });
            while (std::optional<line::Message> heard = its->next())
                hear(*engine, *store, core, std::move(*heard));
            end(*engine);
            page.join();
        }).detach();
    }

    static void end(Engine& engine)
    {
        engine.stopping.store(true);
        engine.stop_requests(true);
        {
            std::lock_guard<std::mutex> const lock(engine.mutex);
        }
        engine.wake.notify_one();
    }

    bool hear_extensions(ext::Store& store, std::weak_ptr<Core> const& weak, std::vector<std::uint8_t> const& bytes)
    {
        std::optional<ext::Mirror> mirror = ext::decode_mirror(bytes);
        if (!mirror)
            return false;
        store.mirror(std::move(*mirror), [files = package_files, weak](ext::Installed const& whose, std::string const& path) {
            std::shared_ptr<Core> const core = weak.lock();
            return core ? files->read(*core->line, whose, path) : std::nullopt;
        });
        return true;
    }

    void hear(Engine& engine, ext::Store& store, std::weak_ptr<Core> const& weak, line::Message message)
    {
        // Of one engine and one kind in order, and beside everything else.
        auto const later = [&](std::function<void(Core&, std::vector<std::uint8_t> const&)> work) {
            strands.submit(engine.number * 256 + static_cast<std::uint64_t>(message.word), [weak, work = std::move(work), bytes = std::move(message.bytes)] {
                if (std::shared_ptr<Core> const core = weak.lock())
                    work(*core, bytes);
            });
        };
        switch (message.word) {
        case Word::Turn: {
            std::optional<line::Turn> told = line::read<line::Turn>(message.bytes);
            if (!told)
                break;
            {
                std::lock_guard<std::mutex> const lock(engine.mutex);
                engine.told_rect = told->rect;
                engine.told_scale = told->scale;
                if (told->clock)
                    scripted_clock().store(*told->clock);
                if (told->clock && !std::exchange(engine.told_clock, told->clock)) // (set after the page began)
                    engine.jobs.push_back([](Browser& page) { page.set_clock([] { return scripted_clock().load(); }); });
                if (told->zooms)
                    engine.told_zoom = std::make_pair(std::move(told->zooms->sites), static_cast<int>(told->zooms->normal));
                std::function<void(Browser&)> job = [](Browser&) { };
                if (told->news)
                    job = [bytes = std::move(*told->news)](Browser& page) { page.m_impl->hear_news(page, bytes); };
                if (told->a_move && engine.last_job_is_a_move && !engine.jobs.empty())
                    engine.jobs.back() = std::move(job);
                else
                    engine.jobs.push_back(std::move(job));
                engine.last_job_is_a_move = told->a_move;
            }
            engine.wake.notify_one();
            break;
        }
        case Word::Probe: {
            static bool const allowed = [] { char const* const asked = std::getenv("SASHFOLD_PAGE_PROBE"); return asked && *asked == '1'; }();
            std::optional<line::Probe> asked = line::read<line::Probe>(message.bytes);
            if (!allowed || !asked)
                break;
            {
                std::lock_guard<std::mutex> const lock(engine.mutex);
                engine.jobs.push_back([asked = std::move(*asked), number = message.number, weak](Browser& page) {
                    probed(page, asked.what, asked.with, [number, weak](std::vector<std::string> is) {
                        if (std::shared_ptr<Core> const core = weak.lock())
                            core->line->answer(number, line::written(line::Probed { std::move(is) }));
                    });
                });
                engine.last_job_is_a_move = false;
            }
            engine.wake.notify_one();
            break;
        }
        case Word::ToLoader:
            later([](Core& core, std::vector<std::uint8_t> const& bytes) {
                if (std::shared_ptr<loading::AskingLoader> const loader = core.loader.lock())
                    loader->hear(bytes);
            });
            break;
        case Word::ToCapture:
            later([](Core& core, std::vector<std::uint8_t> const& bytes) {
                Core::Hears tell;
                {
                    std::lock_guard<std::mutex> const lock(core.mutex);
                    tell = core.capture;
                }
                if (tell)
                    tell(bytes);
            });
            break;
        case Word::ToDatabase:
            later([of = message.of](Core& core, std::vector<std::uint8_t> const& bytes) {
                Core::Hears tell;
                {
                    std::lock_guard<std::mutex> const lock(core.mutex);
                    if (auto const found = core.sessions.find(of); found != core.sessions.end())
                        tell = found->second;
                }
                if (tell)
                    tell(bytes);
            });
            break;
        case Word::KeyDone:
            later([of = message.of](Core& core, std::vector<std::uint8_t> const& bytes) {
                std::function<void(auth::Outcome)> done;
                {
                    std::lock_guard<std::mutex> const lock(core.mutex);
                    if (auto found = core.ceremonies.extract(of))
                        done = std::move(found.mapped());
                }
                auth::Outcome failed;
                failed.error.emplace();
                if (done)
                    done(line::read<auth::Outcome>(bytes).value_or(failed));
            });
            break;
        case Word::Extensions: hear_extensions(store, weak, message.bytes); break;
        case Word::ToExtension: store.bus().post(message.of, std::string(message.bytes.begin(), message.bytes.end())); break;
        case Word::AskTree:
            later([this, of = message.of](Core& core, std::vector<std::uint8_t> const& bytes) {
                if (std::optional<line::TreeQuestion> asked = line::read<line::TreeQuestion>(bytes))
                    accessibility->ask(core, of, std::move(*asked));
            });
            break;
        case Word::LetGo: engine.sender.let_go()(message.of); break;
        case Word::Leave:
            if (std::optional<line::Flag> const script = line::read<line::Flag>(message.bytes); script && script->is) {
                engine.interrupt = true;
                if (engine.waits_for_sign_in)
                    engine.stop_requests(false);
            } else {
                engine.stop_requests(false);
            }
            break;
        case Word::End: end(engine); break;
        case Word::Seen:
            if (std::optional<line::Flag> const seen = line::read<line::Flag>(message.bytes))
                engine.seen->store(seen->is);
            break;
        case Word::Hello:
            if (std::optional<line::Looks> const looks = line::read<line::Looks>(message.bytes))
                use_looks(*looks);
            break;
        default: break; // nothing that is said to a page
        }
    }
};

void Browser::Impl::probed(Browser& page, std::string const& what, std::vector<std::string> const& with, std::function<void(std::vector<std::string>)> done)
{
    auto const first = [&] { return with.empty() ? std::string() : with[0]; };
    auto const number = [&](std::size_t at) { return at < with.size() ? std::atoi(with[at].c_str()) : 0; };
    auto const yes = [](bool is) { return std::vector<std::string> { is ? "1" : "" }; };
    auto const point = [](std::pair<int, int> const& at) { return std::vector<std::string> { std::to_string(at.first), std::to_string(at.second) }; };
    if (what == "page_html")
        done({ page.page_html() });
    else if (what == "layout_text")
        done({ page.layout_text() });
    else if (what == "page_text")
        done({ page.page_text() });
    else if (what == "console_text")
        done({ page.console_text() });
    else if (what == "status_text")
        done({ page.status_text() });
    else if (what == "selected_text")
        done({ page.selected_text() });
    else if (what == "inspected_summary")
        done({ page.inspected_summary() });
    else if (what == "editor_misspellings")
        done({ page.editor_misspellings() });
    else if (what == "menu_text")
        done({ page.menu_text() });
    else if (what == "focused_control_name")
        done({ page.focused_control_name() });
    else if (what == "focused_element_id")
        done({ page.focused_element_id() });
    else if (what == "scroll_y")
        done({ std::to_string(page.scroll_y()) });
    else if (what == "hint_count")
        done({ std::to_string(page.hint_count()) });
    else if (what == "picture_frames")
        done({ std::to_string(page.profile().picture_frames) });
    else if (what == "pictures")
        done({ std::to_string(page.pictures()) });
    else if (what == "menu_open")
        done(yes(page.menu_open()));
    else if (what == "at_work")
        done({ "" }); // (said in its turn: after all that was there before it)
    else if (what == "settle_video") {
        page.settle_video(number(0));
        done({ "" });
    } else if (what == "layout") {
        ChromeLayout const chrome = page.chrome_layout();
        line::Lies lies { { chrome.content, chrome.status, chrome.devtools, chrome.devtools_tree, chrome.devtools_styles }, {} };
        for (MenuBox const& menu : chrome.menus) {
            lies.menus.push_back({ menu.box });
            lies.menus.back().insert(lies.menus.back().end(), menu.rows.begin(), menu.rows.end());
        }
        std::vector<std::uint8_t> const bytes = line::written(lies);
        done({ std::string(bytes.begin(), bytes.end()) });
    } else if (what == "choose_menu_item")
        done(yes(page.choose_menu_item(first())));
    else if (what == "given_as")
        done({ page.given_as(first()) });
    else if (what == "pretend_to_be_at") {
        page.pretend_to_be_at(first());
        done({ "" });
    } else if (what == "focus_control")
        done(yes(page.focus_control(first())));
    else if (what == "focus_element_with_id")
        done(yes(page.focus_element_with_id(first())));
    else if (what == "select_text")
        done(yes(page.select_text(first())));
    else if (what == "inspect_text")
        done(yes(page.inspect_text(first())));
    else if (what == "run_page_script")
        done(yes(page.run_page_script(first())));
    else if (what == "ask_page_script") {
        if (!page.run_page_script(first(), [done](std::string const& json) { done({ json }); }))
            done({});
    } else if (what == "control_value") {
        std::optional<std::string> value = page.control_value(first());
        done(value ? std::vector<std::string> { std::move(*value) } : std::vector<std::string> {});
    } else if (what == "find_text") {
        std::optional<std::pair<int, int>> const at = page.find_text(first(), static_cast<std::size_t>(number(1)));
        done(at ? point(*at) : std::vector<std::string> {});
    } else if (what == "find_labeled") {
        std::optional<Labeled> const at = page.find_labeled(first());
        done(at ? std::vector<std::string> { std::to_string(at->x), std::to_string(at->y), at->checked } : std::vector<std::string> {});
    } else if (what == "box_scroll_at") {
        done(point(page.box_scroll_at(number(0), number(1))));
    } else if (what == "link_at") {
        std::optional<net::Url> const link = page.link_at(number(0), number(1));
        done(link ? std::vector<std::string> { link->serialize() } : std::vector<std::string> {});
    } else
        done({});
}

// The first page in a process makes much that all the later ones use: the
// engine's own names, its tables and the code of its built-in functions, and
// the fonts that most text is in.
void Browser::Impl::ready_for_pages(bool system_fonts)
{
    std::unique_ptr<dom::Document> const document = html::parse_document("<!DOCTYPE html><title></title><p>a</p><script></script>");
    bindings::Realm realm(*document, *net::parse_url("about:blank"), {});
    realm.run("document.querySelector('p').textContent = [1, 2].map(n => `${n}`).join()", "ready");
    if (!system_fonts)
        return;
    for (char const* const family : { "sans-serif", "serif", "monospace" }) {
        for (int const weight : { 400, 700 })
            text::FontManager::instance().resolve({ { family }, weight }).primary();
    }
}

void Browser::be_pages(platform::MessagePipe& pipe)
{
    auto* const here = new Impl::PagesHere; // (never let go: see there)
    auto const house = std::make_shared<Line>(std::shared_ptr<platform::MessagePipe>(std::shared_ptr<void>(), &pipe));
    ask_over(house);
    while (std::optional<line::Message> heard = house->next()) {
        if (heard->word == Word::Begin) {
            here->begin(std::move(*heard));
        } else if (heard->word == Word::Hello) {
            if (std::optional<line::Greeting> const greeting = line::read<line::Greeting>(heard->bytes)) {
                bindings::set_ports_away(greeting->process, [house](bindings::PortDeed deed) { house->say(Word::Port, 0, line::written(deed)); });
                hear_greeting(*greeting);
            }
        } else if (heard->word == Word::Port) {
            if (std::optional<bindings::PortDeed> deed = line::read<bindings::PortDeed>(heard->bytes))
                bindings::port_deed_came(std::move(*deed));
        } else if (heard->word == Word::LinkOver) {
            if (std::optional<line::LinkOver> const over = line::read<line::LinkOver>(heard->bytes))
                links_here().over(*over);
        } else if (heard->word == Word::Assisted) {
            if (std::optional<line::Flag> const is = line::read<line::Flag>(heard->bytes))
                here->assisted(is->is);
        }
    }
}

}

#endif
