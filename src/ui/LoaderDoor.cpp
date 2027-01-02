#include "ui/LoaderDoor.h"

#include "core/Ascii.h"
#include "net/PublicSuffix.h"
#include "ui/Downloads.h"
#include "ui/PdfViewer.h"

#include <algorithm>
#include <iostream>
#include <utility>

namespace sashfold::ui::loading {

std::vector<std::uint8_t> encode(Ask const& ask) { return encode_one_of(ask); }
std::vector<std::uint8_t> encode(Tell const& tell) { return encode_one_of(tell); }
std::optional<Ask> decode_ask(std::uint8_t const* bytes, std::size_t size) { return decode_one_of<Ask>(bytes, size); }
std::optional<Tell> decode_tell(std::uint8_t const* bytes, std::size_t size) { return decode_one_of<Tell>(bytes, size); }

bool RefusingSink::accepts(int status, std::vector<net::Header> const& headers)
{
    std::string const* const type = net::find_header(headers, "content-type");
    return status == 200 && is_download_response(type ? *type : std::string(), net::find_header(headers, "content-disposition"));
}

namespace {

constexpr char page_gone[] = "the page is gone";
constexpr char session_over[] = "the session has ended";

net::FetchResult without_secrets(net::FetchResult result)
{
    if (result.response) {
        result.response->sent_headers.clear();
        std::erase_if(result.response->headers,
            [](net::Header const& header) { return ascii_ci_equals(header.name, "set-cookie") || ascii_ci_equals(header.name, "set-cookie2"); });
    }
    return result;
}

Guard said_of(net::RequestGuard const& guard)
{
    Guard said;
    said.judges_addresses = static_cast<bool>(guard.refusal);
    said.judges_responses = static_cast<bool>(guard.response_refusal);
    said.upgrade_insecure = guard.upgrade_insecure;
    said.client_opaque = guard.client_opaque;
    if (guard.client)
        said.client = Place { *guard.client };
    said.referrer = guard.referrer;
    return said;
}

Owner said_of(net::RequestOwner const& owner)
{
    return { owner.tab >= 0, owner.frame, owner.parent_frame, owner.flow, owner.document, owner.parent_document, owner.sent_by, owner.sent_by_opaque };
}

// A document's body told to the page as it comes.
class BodyTeller final : public net::BodyTap::Relay {
public:
    explicit BodyTeller(std::function<void(BodyStep)> tell)
        : m_tell(std::move(tell))
    {
    }
    void request(net::Url const& url) override
    {
        BodyStep step;
        step.what = BodyStep::What::Request;
        step.url.is = url;
        m_tell(std::move(step));
    }
    void begin(std::string encoding, std::vector<std::string> policies) override
    {
        BodyStep step;
        step.what = BodyStep::What::Begin;
        step.encoding = std::move(encoding);
        step.policies = std::move(policies);
        m_tell(std::move(step));
    }
    void append(std::uint8_t const* data, std::size_t size) override
    {
        BodyStep step;
        step.what = BodyStep::What::Piece;
        step.piece.assign(data, data + size);
        m_tell(std::move(step));
    }
    void silence() override { plain(BodyStep::What::Silence); }
    void end() override { plain(BodyStep::What::End); }

private:
    void plain(BodyStep::What what)
    {
        BodyStep step;
        step.what = what;
        m_tell(std::move(step));
    }
    std::function<void(BodyStep)> const m_tell;
};

}

// --- The window's side: threads ---

bool Errands::submit(std::function<void()> work)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (m_closed)
        return false;
    m_queue.push_back(std::move(work));
    // (A thread that was woken and has not come yet still counts as idle,
    // and what it was woken for is still in the queue.)
    if (m_queue.size() > m_idle)
        m_threads.emplace_back([this] { run(); });
    m_changed.notify_one();
    return true;
}

void Errands::run()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    for (;;) {
        ++m_idle;
        m_changed.wait(lock, [this] { return m_closed || !m_queue.empty(); });
        --m_idle;
        if (m_queue.empty())
            return;
        std::function<void()> work = std::move(m_queue.front());
        m_queue.pop_front();
        lock.unlock();
        work();
        work = nullptr;
        lock.lock();
    }
}

void Errands::close()
{
    std::vector<std::thread> threads;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        m_closed = true;
        threads.swap(m_threads);
    }
    m_changed.notify_all();
    for (std::thread& thread : threads)
        thread.join();
}

// --- The window's side: documents for another site's page ---

std::string site_shown(net::Url const& url)
{
    if (url.scheme == "view-source" || url.scheme == "reader") {
        std::optional<net::Url> const inner = net::parse_url(url.serialize_path());
        return inner ? site_shown(*inner) : std::string();
    }
    std::string site = net::site_of(url);
    return site == "null" ? std::string() : site;
}

bool PageSite::is_foreign(net::Url const& from)
{
    std::string site = site_shown(from);
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (site.empty())
        return false;
    if (!m_is.empty())
        return site != m_is;
    if (m_may_be && !m_may_be(site))
        return true;
    m_is = std::move(site);
    return false;
}

bool PageSite::frames_another_site(net::Url const& from) const
{
    std::string const site = site_shown(from);
    std::lock_guard<std::mutex> const lock(m_mutex);
    return !site.empty() && !m_is.empty() && site != m_is;
}

void PageSite::set_within(std::string tab_site)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    m_within = std::move(tab_site);
}

std::string PageSite::within() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_within;
}

void PageSite::set_first(std::function<bool(std::string const&)> may_be)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    m_may_be = std::move(may_be);
}

void PageSite::frames(net::Url const& document)
{
    std::string site = site_shown(document);
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (!site.empty() && m_framed.size() < 4096)
        m_framed.insert(std::move(site));
}

bool PageSite::may_be_from(std::string_view origin) const
{
    std::optional<net::Url> const url = net::parse_url(origin);
    std::string const site = url ? site_shown(*url) : std::string();
    if (!url)
        return origin.empty() || origin == "null";
    std::lock_guard<std::mutex> const lock(m_mutex);
    return site.empty() || site == m_is || m_framed.contains(site);
}

bool PageSite::may_speak_for(net::Url const& address, char const* what) const
{
    std::string const site = site_shown(address);
    std::string const own = is();
    if (site.empty() || site == own)
        return true;
    std::cerr << "a page of " << (own.empty() ? "no site" : own) << " was refused " << what << " of " << site << "\n";
    return false;
}

bool PageSite::may_speak_for(std::string_view address, char const* what) const
{
    std::optional<net::Url> const url = net::parse_url(address);
    return url ? may_speak_for(*url, what) : address.empty() || address == "null";
}

bool PageSite::may_store_in(std::string_view place, char const* what) const
{
    // (An extension's frame has its extension's storage, in any page.)
    if (place.starts_with("chrome-extension://") || place.starts_with("moz-extension://"))
        return true;
    std::size_t const within = place.find('^');
    // A page that is a frame keeps what it stores under its tab's site, and
    // nowhere else: its own site's, inside that one's pages.
    if (std::string const under = this->within(); !under.empty()) {
        if (within == std::string_view::npos)
            return may_speak_for(place, what) && site_shown(net::parse_url(place).value_or(net::Url {})) == under;
        std::optional<net::Url> const outer = net::parse_url(place.substr(within + 1));
        return outer && site_shown(*outer) == under && may_speak_for(place.substr(0, within), what);
    }
    return may_speak_for(within == std::string_view::npos ? place : place.substr(within + 1), what);
}

void PageSite::send_to(net::Url const& file)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    m_sent_to = file.serialize(true);
}

bool PageSite::may_read(net::Url const& file, bool as_document) const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_is == "file:" || (as_document && !m_sent_to.empty() && file.serialize(true) == m_sent_to);
}

HandedDocument::HandedDocument(net::Url asked, net::Url from, std::uint64_t group, std::shared_ptr<net::Stopper> stopper)
    : m_number([] {
        static std::atomic<std::uint64_t> last { 0 };
        return ++last;
    }())
    , m_asked(std::move(asked))
    , m_from(std::move(from))
    , m_group(group)
    , m_stopper(std::move(stopper))
{
}

void HandedDocument::tell(Tell one)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (m_to)
        m_to(std::move(one));
    else
        m_told.push_back(std::move(one));
}

void HandedDocument::give(std::function<void(Tell)> to, std::shared_ptr<net::Stopper> const& ends_with)
{
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        m_to = std::move(to);
        for (Tell& one : m_told)
            m_to(std::move(one));
        m_told.clear();
    }
    if (ends_with && m_stopper)
        m_cut = std::make_unique<net::Stopper::Cut>(ends_with, [stopper = m_stopper] { stopper->stop(); });
}

void HandedDocument::stop()
{
    if (m_stopper)
        m_stopper->stop();
}

void HandedOver::keep(std::shared_ptr<HandedDocument> one)
{
    std::shared_ptr<HandedDocument> gone;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        if (m_closed) {
            gone = std::move(one);
        } else {
            m_last.push_back(std::move(one));
            if (m_last.size() > m_most) {
                gone = std::move(m_last.front());
                m_last.pop_front();
            }
        }
    }
    if (gone)
        gone->stop();
}

std::shared_ptr<HandedDocument> HandedOver::take(std::uint64_t number)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    auto const found = std::find_if(m_last.begin(), m_last.end(), [&](auto const& one) { return one->number() == number; });
    if (found == m_last.end())
        return nullptr;
    std::shared_ptr<HandedDocument> one = std::move(*found);
    m_last.erase(found);
    return one;
}

void HandedOver::drop(std::uint64_t group)
{
    std::vector<std::shared_ptr<HandedDocument>> gone;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        std::erase_if(m_last, [&](auto const& one) {
            if (one->group() != group)
                return false;
            gone.push_back(one);
            return true;
        });
    }
    for (std::shared_ptr<HandedDocument> const& one : gone)
        one->stop();
}

void HandedOver::close()
{
    std::deque<std::shared_ptr<HandedDocument>> gone;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        m_closed = true;
        gone.swap(m_last);
    }
    for (std::shared_ptr<HandedDocument> const& one : gone)
        one->stop();
}

// --- The window's side: a page's desk ---

Desk::Desk(Loader& loader, std::shared_ptr<Errands> errands, Of of, std::function<void(std::vector<std::uint8_t>)> tell)
    : m_loader(loader)
    , m_errands(std::move(errands))
    , m_of(std::move(of))
    , m_tell(std::move(tell))
{
}

void Desk::hear(std::vector<std::uint8_t> const& bytes)
{
    std::optional<Ask> ask = decode_ask(bytes.data(), bytes.size());
    if (!ask) {
        std::cerr << "what a page asked to load could not be read (" << bytes.size() << " bytes)\n";
        return;
    }
    if (auto* const one = std::get_if<Begin>(&*ask)) {
        begin(std::move(*one));
    } else if (auto const* const stop = std::get_if<Stop>(&*ask)) {
        std::shared_ptr<net::Stopper> stopper;
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            m_stopped.insert(stop->with);
            while (m_stopped.size() > 1024)
                m_stopped.erase(m_stopped.begin());
            if (auto const found = m_stoppers.find(stop->with); found != m_stoppers.end()) {
                stopper = std::move(found->second);
                m_stoppers.erase(found);
            }
        }
        if (stopper)
            stopper->stop();
        if (m_of.handed)
            m_of.handed->drop(stop->with);
        if (m_of.frames_handed)
            m_of.frames_handed->drop(stop->with);
    } else if (auto* const judged = std::get_if<Judged>(&*ask)) {
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            if (auto const found = m_questions.find(judged->question); found != m_questions.end()) {
                found->second.answered = true;
                found->second.refusal = std::move(judged->refusal);
            }
        }
        m_judged.notify_all();
    } else if (auto const* const ahead = std::get_if<Preconnect>(&*ask)) {
        m_loader.preconnect(ahead->url.is, ahead->first_party.is, ahead->name_only, m_of.container);
    } else if (auto* const opening = std::get_if<OpenSocket>(&*ask)) {
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            if (m_closed || !m_sockets.try_emplace(opening->number, std::make_shared<Socket>()).second)
                return;
        }
        // (Whether it may go is asked of the page, which this message's
        // thread does not wait for.)
        std::shared_ptr<Desk> const self = shared_from_this();
        std::uint64_t const number = opening->number;
        errand({ [self, asked = std::move(*opening)] { self->open(asked); }, [self, number] {
                    self->say(SocketFailed { number, session_over });
                    self->say(SocketClosed { number, 1006, std::string(), false });
                } });
    } else if (auto const* const sent = std::get_if<SendOnSocket>(&*ask)) {
        if (std::shared_ptr<Socket> const on = socket_of(sent->number)) {
            if (std::shared_ptr<net::WebSocket> const open = [&] {
                    std::lock_guard<std::mutex> const lock(m_mutex);
                    return on->is;
                }())
                open->send(sent->binary, sent->data);
        }
    } else if (auto* const closing = std::get_if<CloseSocket>(&*ask)) {
        std::shared_ptr<net::WebSocket> open;
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            auto const found = m_sockets.find(closing->number);
            if (found == m_sockets.end())
                return;
            open = found->second->is;
            if (!open)
                found->second->close = *closing;
        }
        if (open)
            open->close(closing->code, closing->reason);
    } else if (auto const* const aborted = std::get_if<AbortSocket>(&*ask)) {
        std::shared_ptr<Socket> gone;
        std::shared_ptr<net::WebSocket> open;
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            auto const found = m_sockets.find(aborted->number);
            if (found == m_sockets.end())
                return;
            gone = std::move(found->second);
            open = gone->is;
            m_sockets.erase(found);
        }
        gone->backlog->end();
        if (open)
            open->abort();
    } else if (auto const* const took = std::get_if<TookFromSocket>(&*ask)) {
        if (std::shared_ptr<Socket> const on = socket_of(took->number))
            on->backlog->take(static_cast<std::size_t>(took->bytes));
    }
}

void Desk::close()
{
    std::map<std::uint64_t, std::shared_ptr<net::Stopper>> stoppers;
    std::map<std::uint64_t, std::shared_ptr<Socket>> sockets;
    std::vector<std::shared_ptr<net::WebSocket>> open;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        m_closed = true;
        stoppers.swap(m_stoppers);
        sockets.swap(m_sockets);
        for (auto const& [number, one] : sockets) {
            if (one->is)
                open.push_back(one->is);
        }
    }
    m_judged.notify_all();
    if (m_of.handed)
        m_of.handed->close();
    if (m_of.frames_handed)
        m_of.frames_handed->close();
    for (auto const& [number, stopper] : stoppers)
        stopper->stop();
    for (auto const& [number, one] : sockets)
        one->backlog->end();
    for (std::shared_ptr<net::WebSocket> const& one : open)
        one->abort();
}

std::shared_ptr<Desk::Socket> Desk::socket_of(std::uint64_t number)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    auto const found = m_sockets.find(number);
    return found == m_sockets.end() ? nullptr : found->second;
}

void Desk::ended(std::uint64_t number, net::FetchResult result)
{
    say(Ended { number, Result { without_secrets(std::move(result)) } });
}

// Asked of the page and waited for, on the thread that fetches.
std::optional<std::string> Desk::judged(std::function<Tell(std::uint64_t question)> const& ask)
{
    std::uint64_t number = 0;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        if (m_closed)
            return page_gone;
        number = ++m_last_question;
        m_questions.try_emplace(number);
    }
    say(ask(number));
    std::unique_lock<std::mutex> lock(m_mutex);
    Question& question = m_questions.at(number);
    m_judged.wait(lock, [&] { return question.answered || m_closed; });
    std::optional<std::string> refusal = question.answered ? std::move(question.refusal) : std::optional<std::string>(page_gone);
    m_questions.erase(number);
    return refusal;
}

net::RequestGuard Desk::guard_of(Guard const& said, std::uint64_t number)
{
    net::RequestGuard guard;
    if (said.judges_addresses) {
        guard.refusal = [self = shared_from_this(), number](net::Url const& url, bool redirected) {
            return self->judged([&](std::uint64_t question) -> Tell { return MayGo { question, number, Place { url }, redirected }; });
        };
    }
    if (said.judges_responses) {
        guard.response_refusal = [self = shared_from_this(), number](net::Url const& url, std::vector<net::Header> const& headers) {
            return self->judged([&](std::uint64_t question) -> Tell { return MayUse { question, number, Place { url }, headers }; });
        };
    }
    guard.upgrade_insecure = said.upgrade_insecure;
    guard.client_opaque = said.client_opaque;
    if (said.client)
        guard.client = said.client->is;
    guard.referrer = said.referrer;
    return guard;
}

net::RequestOwner Desk::owner_of(Owner const& said, std::uint64_t stops_with)
{
    net::RequestOwner owner;
    owner.tab = said.of_tab ? m_of.tab : -1;
    owner.frame = said.frame;
    owner.parent_frame = said.parent_frame;
    owner.flow = said.flow;
    owner.document = said.document;
    owner.parent_document = said.parent_document;
    owner.sent_by = said.sent_by;
    owner.sent_by_opaque = said.sent_by_opaque;
    if (stops_with == never_stopped)
        return owner;
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (m_closed || stops_with == stopped_already || m_stopped.contains(stops_with)) {
        owner.stop = std::make_shared<net::Stopper>();
        owner.stop->stop();
        return owner;
    }
    std::shared_ptr<net::Stopper>& stopper = m_stoppers[stops_with];
    if (!stopper)
        stopper = std::make_shared<net::Stopper>();
    owner.stop = stopper;
    return owner;
}

// A script's request, with the page's say on what a preflight is answered.
net::ResourceRequest Desk::request_of(Begin const& ask)
{
    net::ResourceRequest request = ask.request ? ask.request->is : net::ResourceRequest {};
    if (request.preflight) {
        request.preflight_refusal = [self = shared_from_this(), number = ask.number](net::FetchResult const& answer) {
            return self->judged([&](std::uint64_t question) -> Tell { return MayFollow { question, number, Result { without_secrets(answer) } }; });
        };
    }
    return request;
}

// Whose it is, is known by where its response is from. Until then the page is
// told nothing of it, if it could be another site's; a file to save is nobody's
// page, and stays with the one that asked.
struct Desk::Document {
    std::uint64_t number = 0; // the page's
    std::uint64_t group = never_stopped;
    net::Url asked;
    std::shared_ptr<net::Stopper> stopper;
    bool told_as_it_arrives = false;
    std::atomic<bool> file { false };
    // (By the fetching thread, and when that is done by who takes its result.)
    net::Url from;
    bool foreign = false;
    bool silent = false;
    std::vector<BodyStep> held;
    std::shared_ptr<HandedDocument> handed;
};

std::shared_ptr<net::BodySink> Desk::sink_of(Begin const& ask, std::shared_ptr<Document> const& of)
{
    if (ask.files == Files::Refused)
        return std::make_shared<RefusingSink>();
    if (ask.files != Files::Saved || !m_of.save)
        return nullptr;
    return m_of.save(ask.referrer, [self = shared_from_this(), number = ask.number, of](std::uint64_t download, std::string name) {
        if (of)
            of->file = true;
        self->say(Taken { number, download, std::move(name) });
    });
}

// What comes of a ticket of the loader's own is told when it has.
void Failures::note(net::Url const& url, std::string error)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    std::string host = url.host;
    std::erase_if(m_last, [&](auto const& one) { return one.first == host; });
    if (m_last.size() >= most)
        m_last.pop_front();
    m_last.emplace_back(std::move(host), std::move(error));
}

std::optional<std::string> Failures::of(std::string const& host) const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    auto const found = std::find_if(m_last.begin(), m_last.end(), [&](auto const& one) { return one.first == host; });
    return found == m_last.end() ? std::nullopt : std::optional<std::string>(found->second);
}

void Desk::note_failure(Begin const& ask, net::FetchResult const& result)
{
    bool const document = ask.way == Way::Document || ask.way == Way::DocumentAhead || ask.way == Way::Post || ask.way == Way::PostAhead;
    if (m_of.failures && document && !result.response)
        m_of.failures->note(result.failed_at ? *result.failed_at : ask.url.is, result.error);
}

std::shared_ptr<Desk::Document> Desk::document_of(Begin const& ask, std::shared_ptr<net::Stopper> stopper)
{
    if (!m_of.site || !m_of.handed)
        return nullptr;
    auto of = std::make_shared<Document>();
    of->number = ask.number;
    of->group = ask.stops_with;
    of->asked = ask.url.is;
    of->from = ask.url.is;
    of->stopper = std::move(stopper);
    of->told_as_it_arrives = ask.as_it_arrives;
    return of;
}

void Desk::came(Document& of, BodyStep step)
{
    if (of.handed)
        return of.handed->tell(std::move(step));
    if (of.file)
        return;
    step.number = of.number;
    if (step.what == BodyStep::What::Request) {
        of.from = step.url.is;
        of.foreign = false;
        of.held.clear();
        of.held.push_back(std::move(step));
        return;
    }
    if (step.what == BodyStep::What::Begin)
        of.foreign = m_of.site->is_foreign(of.from);
    of.silent = of.silent || step.what == BodyStep::What::Silence;
    if (!of.foreign) {
        of.held.push_back(std::move(step));
        for (BodyStep const& one : of.held) {
            if (of.told_as_it_arrives)
                say(one);
        }
        of.held.clear();
        return;
    }
    // (Whether it is a file is known by the time its first piece comes.)
    bool const page = step.what == BodyStep::What::Piece;
    of.held.push_back(std::move(step));
    if (page)
        hand_over(of, of.from, {});
}

void Desk::hand_over(Document& of, net::Url const& from, std::string error)
{
    {
        // (It does not end with the page it is taken from.)
        std::lock_guard<std::mutex> const lock(m_mutex);
        if (auto const found = m_stoppers.find(of.group); found != m_stoppers.end() && found->second == of.stopper)
            m_stoppers.erase(found);
    }
    of.handed = std::make_shared<HandedDocument>(of.asked, from, of.group, of.stopper);
    for (BodyStep& one : of.held)
        of.handed->tell(std::move(one));
    of.held.clear();
    if (of.silent) {
        BodyStep silence;
        silence.what = BodyStep::What::Silence;
        of.handed->tell(std::move(silence));
    }
    m_of.handed->keep(of.handed);
    net::FetchResult told;
    told.error = std::move(error); // for a page that has another way to try
    told.handed = of.handed->number();
    ended(of.number, std::move(told));
}

void Desk::document_ended(Begin const& ask, std::shared_ptr<Document> const& of, net::FetchResult result)
{
    note_failure(ask, result);
    if (!of)
        return ended(ask.number, std::move(result));
    bool const stopped = of->stopper && of->stopper->stopped();
    if (!of->handed && !of->file && !stopped) {
        net::Url const& from = result.response ? result.response->final_url : result.failed_at ? *result.failed_at : ask.url.is;
        if (m_of.site->is_foreign(from))
            hand_over(*of, from, result.error);
    }
    if (of->handed)
        of->handed->tell(Ended { ask.number, Result { without_secrets(std::move(result)) } });
    else
        ended(ask.number, std::move(result));
}

void Desk::errand(Errand one)
{
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        if (m_at_once >= most_at_once) {
            m_waiting.push_back(std::move(one));
            return;
        }
        ++m_at_once;
    }
    bool const taken = m_errands->submit([self = shared_from_this(), work = std::move(one.work)] {
        work();
        self->errand_over();
    });
    if (taken)
        return;
    one.too_late();
    errand_over();
}

void Desk::errand_over()
{
    Errand next;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        --m_at_once;
        if (m_waiting.empty())
            return;
        next = std::move(m_waiting.front());
        m_waiting.pop_front();
    }
    errand(std::move(next));
}

void Desk::begin(Begin ask)
{
    bool const as_document = ask.way == Way::Document || ask.way == Way::DocumentAhead;
    if (ask.url.is.scheme == "file" && (m_of.site ? !m_of.site->may_read(ask.url.is, as_document) : m_of.reads_files && !m_of.reads_files->load()))
        return ended(ask.number, { std::nullopt, "a web page cannot read local files" });
    // (What a document's own load asks for names no first party.)
    if (m_of.site && !ask.first_party.is.scheme.empty() && !m_of.site->may_speak_for(ask.first_party.is, "a request"))
        return ended(ask.number, { std::nullopt, "the request is for another site's page" });
    // (A framed page's requests are made for the page of the tab it is in,
    // which only the window knows.)
    if (m_of.framed_under && !ask.first_party.is.scheme.empty())
        ask.first_party.is = *m_of.framed_under;
    std::shared_ptr<net::FetchTicket> ticket;
    // (What goes on by itself is begun here; the rest has a thread that
    // waits for it, as the page does.)
    switch (ask.way) {
    case Way::DocumentAhead:
    case Way::PostAhead: {
        net::RequestOwner owner = owner_of(ask.owner, ask.stops_with);
        std::shared_ptr<Document> const of = document_of(ask, owner.stop);
        net::RequestOwnerScope const asking(std::move(owner));
        if (ask.way == Way::PostAhead) {
            ticket = m_loader.submit_ahead(ask.url.is, ask.referrer, ask.form.value_or(net::PostedForm {}), m_of.container);
        } else {
            std::shared_ptr<net::BodyTap> tap;
            if (of) {
                tap = std::make_shared<net::BodyTap>(std::make_shared<BodyTeller>([self = shared_from_this(), of](BodyStep step) { self->came(*of, std::move(step)); }));
            } else if (ask.as_it_arrives) {
                tap = std::make_shared<net::BodyTap>(std::make_shared<BodyTeller>([self = shared_from_this(), number = ask.number](BodyStep step) {
                    step.number = number;
                    self->say(step);
                }));
            }
            ticket = m_loader.load_ahead_into(ask.url.is, ask.referrer, ask.bypass_cache, m_of.container, std::move(tap), sink_of(ask, of));
        }
        if (ticket) {
            ticket->on_done([self = shared_from_this(), ask, of, ticket] { self->document_ended(ask, of, ticket->take()); });
            return;
        }
        ask.way = ask.way == Way::PostAhead ? Way::Post : Way::Document;
        break;
    }
    case Way::Handed: {
        std::shared_ptr<HandedDocument> const one = m_of.handed ? m_of.handed->take(ask.handed) : nullptr;
        if (!one)
            return ended(ask.number, { std::nullopt, "the document is no longer there" });
        one->give(
            [self = shared_from_this(), number = ask.number, in_pieces = ask.as_it_arrives, from = one->from()](Tell told) {
                if (auto* const step = std::get_if<BodyStep>(&told)) {
                    step->number = number;
                    if (!in_pieces)
                        return;
                } else if (auto* const over = std::get_if<Ended>(&told)) {
                    over->number = number;
                    net::FetchResult const& result = over->result.is;
                    if (self->m_of.failures && !result.response)
                        self->m_of.failures->note(result.failed_at ? *result.failed_at : from, result.error);
                }
                self->say(told);
            },
            owner_of(ask.owner, ask.stops_with).stop);
        return;
    }
    case Way::Prefetch: {
        if (m_of.site && ask.kind.is == net::ResourceKind::Subdocument)
            m_of.site->frames(ask.url.is);
        net::RequestOwnerScope const asking(owner_of(ask.owner, ask.stops_with));
        std::function<void(net::FetchResult const&)> arrived;
        if (ask.given_ahead) {
            arrived = [self = shared_from_this(), number = ask.number](net::FetchResult const& result) {
                self->say(Arrived { number, Result { without_secrets(result) } });
            };
        }
        ticket = m_loader.prefetch(ask.url.is, ask.first_party.is, ask.referrer, ask.kind.is, m_of.container, std::move(arrived));
        if (ticket)
            return ticket->on_done([self = shared_from_this(), number = ask.number] { self->ended(number, {}); });
        return ended(ask.number, {});
    }
    case Way::Background:
    case Way::ResourceInBackground: {
        net::RequestOwnerScope const asking(owner_of(ask.owner, ask.stops_with));
        auto const done = [self = shared_from_this(), number = ask.number](net::FetchResult const& result) { self->ended(number, result); };
        if (ask.way == Way::Background
                ? m_loader.fetch_in_background(ask.url.is, ask.first_party.is, ask.referrer, ask.kind.is, m_of.container, done)
                : m_loader.load_resource_in_background(ask.url.is, ask.first_party.is, ask.referrer, request_of(ask),
                      guard_of(ask.guard, ask.number), m_of.container, done))
            return;
        ask.way = ask.way == Way::Background ? Way::Subresource : Way::Resource;
        break;
    }
    default: break;
    }
    std::shared_ptr<Desk> const self = shared_from_this();
    std::uint64_t const number = ask.number;
    errand({ [self, asked = std::move(ask)] { self->carry_out(asked); }, [self, number] { self->ended(number, { std::nullopt, session_over }); } });
}

void Desk::carry_out(Begin const& ask)
{
    // A wait for the reader is told, so that the page's thread lets its
    // window go on.
    net::set_thread_turn([this, number = ask.number] { say(Waits { number, true }); }, [this, number = ask.number] { say(Waits { number, false }); });
    net::FetchResult result;
    std::shared_ptr<Document> of;
    {
        net::RequestOwner owner = owner_of(ask.owner, ask.stops_with);
        if (ask.way == Way::Document || ask.way == Way::DocumentAhead || ask.way == Way::Post || ask.way == Way::PostAhead)
            of = document_of(ask, owner.stop);
        net::RequestOwnerScope const asking(std::move(owner));
        net::RequestGuard const guard = guard_of(ask.guard, ask.number);
        net::PostedForm const form = ask.form.value_or(net::PostedForm {});
        std::string const& container = m_of.container;
        switch (ask.way) {
        case Way::Document:
        case Way::DocumentAhead: result = m_loader.load(ask.url.is, ask.referrer, ask.bypass_cache, container); break;
        case Way::Post:
        case Way::PostAhead: result = m_loader.submit(ask.url.is, ask.referrer, form, container); break;
        case Way::PostInFrame:
            result = m_loader.submit_in_frame(ask.url.is, ask.first_party.is, ask.referrer, form, ask.kind.is, guard, container);
            break;
        case Way::Frame:
            result = m_loader.load_frame(ask.url.is, ask.first_party.is, ask.referrer, guard, container, sink_of(ask));
            break;
        case Way::Subresource:
        case Way::Prefetch:
        case Way::Background:
            result = m_loader.load_subresource(ask.url.is, ask.first_party.is, ask.referrer, ask.kind.is, guard, container);
            break;
        case Way::Resource:
        case Way::ResourceInBackground:
            result = m_loader.load_resource(ask.url.is, ask.first_party.is, ask.referrer, request_of(ask), guard, container);
            break;
        case Way::Handed: break; // (begin has given it)
        }
    }
    net::set_thread_turn(nullptr, nullptr);
    bool const for_a_frame = ask.way == Way::Frame || ask.way == Way::PostInFrame || (ask.way == Way::Subresource && ask.kind.is == net::ResourceKind::Subdocument);
    if (for_a_frame && ask.frame_may_go && m_of.site && m_of.frames_handed && result.response && m_of.site->frames_another_site(result.response->final_url)) {
        // Another site's: kept whole, for the page that will show it in the
        // frame's place. The page that asked is told that much and no more.
        auto handed = std::make_shared<HandedDocument>(ask.url.is, result.response->final_url, ask.stops_with, nullptr);
        handed->tell(Ended { ask.number, Result { without_secrets(std::move(result)) } });
        net::FetchResult told;
        told.handed = handed->number();
        m_of.frames_handed->keep(std::move(handed));
        return ended(ask.number, std::move(told));
    }
    if (m_of.site && result.response && for_a_frame)
        m_of.site->frames(result.response->final_url);
    document_ended(ask, of, std::move(result));
}

void Desk::open(OpenSocket const& ask)
{
    std::shared_ptr<Socket> const entry = socket_of(ask.number);
    if (!entry)
        return; // given up before it began
    if (m_of.site && !m_of.site->may_speak_for(ask.first_party.is, "a socket")) {
        say(SocketFailed { ask.number, "the socket is for another site's page" });
        say(SocketClosed { ask.number, 1006, std::string(), false });
        std::lock_guard<std::mutex> const lock(m_mutex);
        m_sockets.erase(ask.number);
        return;
    }
    net::WebSocket::Request request;
    request.url = ask.url.is;
    request.protocols = ask.protocols;
    request.origin = ask.origin;
    net::WebSocket::Events events;
    std::uint64_t const number = ask.number;
    std::shared_ptr<Desk> const self = shared_from_this();
    events.open = [self, number](std::string const& protocol) { self->say(SocketOpen { number, protocol }); };
    events.message = [self, number, backlog = entry->backlog](bool binary, std::vector<std::uint8_t> data) {
        backlog->add(data.size());
        self->say(SocketMessage { number, binary, std::move(data) });
    };
    events.sent = [self, number](std::size_t bytes) { self->say(SocketSent { number, bytes }); };
    events.failed = [self, number](std::string const& why) { self->say(SocketFailed { number, why }); };
    events.closed = [self, number](int code, std::string reason, bool clean) {
        std::shared_ptr<Socket> over;
        {
            std::lock_guard<std::mutex> const lock(self->m_mutex);
            if (auto const found = self->m_sockets.find(number); found != self->m_sockets.end()) {
                over = std::move(found->second);
                self->m_sockets.erase(found);
            }
        }
        self->say(SocketClosed { number, code, std::move(reason), clean });
    };
    events.backlog = entry->backlog;
    std::string refused;
    std::shared_ptr<net::WebSocket> opened;
    {
        net::RequestOwnerScope const asking(owner_of(ask.owner, never_stopped));
        opened = m_loader.open_websocket(std::move(request), events, ask.first_party.is, guard_of(ask.guard, number), refused, m_of.container);
    }
    if (!opened) {
        events.failed(refused);
        events.closed(1006, std::string(), false);
        return;
    }
    bool given_up = false;
    std::optional<CloseSocket> close;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        entry->is = opened;
        close = std::move(entry->close);
        auto const found = m_sockets.find(number);
        given_up = found == m_sockets.end();
    }
    if (given_up)
        opened->abort(); // (or it is over, which this does nothing to)
    else if (close)
        opened->close(close->code, close->reason);
}

std::shared_ptr<Loader> asking_loader(Loader& loader, std::shared_ptr<Errands> errands, Desk::Of of, std::function<void()> wake)
{
    auto const page = std::make_shared<std::weak_ptr<AskingLoader>>();
    auto const desk = std::make_shared<Desk>(loader, std::move(errands), std::move(of), [page](std::vector<std::uint8_t> bytes) {
        if (std::shared_ptr<AskingLoader> const there = page->lock())
            there->hear(bytes);
    });
    auto made = std::make_shared<AskingLoader>([desk](std::vector<std::uint8_t> bytes) { desk->hear(bytes); }, &loader, std::move(wake),
        [desk] { desk->close(); });
    *page = made; // before anything is asked
    return made;
}

// --- The page's side: a socket ---

class AskingLoader::Socket final : public net::WebSocket, public std::enable_shared_from_this<AskingLoader::Socket> {
public:
    Socket(std::weak_ptr<AskingLoader> loader, std::uint64_t number, Events events)
        : m_loader(std::move(loader))
        , m_number(number)
        , m_events(std::move(events))
    {
    }

    bool send(bool binary, std::span<std::uint8_t const> data) override
    {
        if (!m_open || m_closing)
            return false;
        std::shared_ptr<AskingLoader> const loader = m_loader.lock();
        if (!loader)
            return false;
        if (m_queued.fetch_add(data.size()) + data.size() > max_queued) {
            // No room for it: the message is lost, and the connection with it.
            over();
            loader->send(AbortSocket { m_number });
            loader->socket_of(m_number, true);
            if (m_events.closed)
                m_events.closed(1006, std::string(), false);
            return false;
        }
        loader->send(SendOnSocket { m_number, binary, { data.begin(), data.end() } });
        return true;
    }
    void close(std::optional<int> code, std::string const& reason) override
    {
        if (m_closing.exchange(true))
            return;
        if (std::shared_ptr<AskingLoader> const loader = m_loader.lock())
            loader->send(CloseSocket { m_number, code ? std::optional<std::int32_t>(*code) : std::nullopt, reason });
    }
    void abort() override
    {
        over();
        if (std::shared_ptr<AskingLoader> const loader = m_loader.lock()) {
            if (loader->socket_of(m_number, true))
                loader->send(AbortSocket { m_number });
        }
    }

    // What of it the page has taken, said a good part of the room at a time.
    void took(std::size_t bytes)
    {
        constexpr std::size_t at_least = net::Backlog::most / 8;
        if (m_took.fetch_add(bytes) + bytes < at_least)
            return;
        std::size_t const taken = m_took.exchange(0);
        std::shared_ptr<AskingLoader> const loader = m_loader.lock();
        if (loader && taken > 0)
            loader->send(TookFromSocket { m_number, taken });
    }

    void hear(SocketOpen const& told)
    {
        if (m_over)
            return;
        m_open = true;
        if (m_events.open)
            m_events.open(told.protocol);
    }
    void hear(SocketMessage told)
    {
        if (!m_over && !m_closing && m_events.message)
            m_events.message(told.binary, std::move(told.data));
        else
            took(told.data.size());
    }
    void hear(SocketSent const& told)
    {
        std::size_t const bytes = static_cast<std::size_t>(told.bytes);
        m_queued.fetch_sub(std::min(bytes, m_queued.load()));
        if (!m_over && m_events.sent)
            m_events.sent(bytes);
    }
    void hear(SocketFailed const& told)
    {
        if (!m_over && m_events.failed)
            m_events.failed(told.why);
    }
    void hear(SocketClosed const& told)
    {
        if (!over() && m_events.closed)
            m_events.closed(told.code, told.reason, told.clean);
    }

private:
    // Whether it was already.
    bool over()
    {
        m_open = false;
        return m_over.exchange(true);
    }
    std::weak_ptr<AskingLoader> const m_loader;
    std::uint64_t const m_number;
    Events const m_events;
    std::atomic<bool> m_open { false };
    std::atomic<bool> m_closing { false };
    std::atomic<bool> m_over { false };
    std::atomic<std::size_t> m_queued { 0 };
    std::atomic<std::size_t> m_took { 0 };
};

// --- The page's side: its loader ---

AskingLoader::AskingLoader(std::function<void(std::vector<std::uint8_t>)> send, Loader* beside, std::function<void()> wake, std::function<void()> gone)
    : m_send(std::move(send))
    , m_beside(beside)
    , m_wake(std::move(wake))
    , m_gone(std::move(gone))
{
    if (m_wake)
        m_drawing.set_on_done(m_wake);
}

AskingLoader::~AskingLoader()
{
    if (m_gone)
        m_gone();
}

std::shared_ptr<AskingLoader::Pending> AskingLoader::pending(std::uint64_t number)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    auto const found = m_pending.find(number);
    return found == m_pending.end() ? nullptr : found->second;
}

std::shared_ptr<AskingLoader::Socket> AskingLoader::socket_of(std::uint64_t number, bool over)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    auto const found = m_sockets.find(number);
    if (found == m_sockets.end())
        return nullptr;
    std::shared_ptr<Socket> const is = found->second;
    if (over) {
        m_sockets.erase(found);
        m_pending.erase(number); // (what is asked about it)
    }
    return is;
}

// A request is over: once what arrived of it ahead has been looked at.
void AskingLoader::end(Ended told)
{
    std::shared_ptr<Pending> over;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        auto const found = m_pending.find(told.number);
        if (found == m_pending.end())
            return;
        if (found->second->arriving) {
            found->second->ended = std::move(told);
            return;
        }
        over = std::move(found->second);
        m_pending.erase(found);
    }
    if (over->done)
        over->done(told.result.is);
    over->ticket->answer(std::move(told.result.is));
    if (m_wake)
        m_wake();
}

void AskingLoader::hear(std::vector<std::uint8_t> const& bytes)
{
    std::optional<Tell> tell = decode_tell(bytes.data(), bytes.size());
    if (!tell) {
        std::cerr << "what a page was told of its loading could not be read (" << bytes.size() << " bytes)\n";
        return;
    }
    if (auto* const ended = std::get_if<Ended>(&*tell)) {
        end(std::move(*ended));
    } else if (auto* const ahead = std::get_if<Arrived>(&*tell)) {
        std::shared_ptr<Pending> const of = pending(ahead->number);
        if (!of || !of->arrived)
            return;
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            if (std::exchange(of->arriving, true))
                return; // (it is told once)
        }
        m_arriving.submit([this, of, came = std::make_shared<net::FetchResult const>(std::move(ahead->result.is))] {
            of->arrived(*came);
            std::optional<Ended> over;
            {
                std::lock_guard<std::mutex> const lock(m_mutex);
                of->arriving = false;
                over = std::exchange(of->ended, std::nullopt);
            }
            if (over)
                end(std::move(*over));
            return net::FetchResult {};
        });
    } else if (auto const* const waits = std::get_if<Waits>(&*tell)) {
        if (std::shared_ptr<Pending> const of = pending(waits->number))
            of->ticket->set_aside(waits->waits);
    } else if (auto const* const go = std::get_if<MayGo>(&*tell)) {
        std::shared_ptr<Pending> const of = pending(go->number);
        send(Judged { go->question, of && of->guard.refusal ? of->guard.refusal(go->url.is, go->redirected) : std::optional<std::string>(page_gone) });
    } else if (auto const* const use = std::get_if<MayUse>(&*tell)) {
        std::shared_ptr<Pending> const of = pending(use->number);
        send(Judged { use->question,
            of && of->guard.response_refusal ? of->guard.response_refusal(use->url.is, use->headers) : std::optional<std::string>(page_gone) });
    } else if (auto const* const follow = std::get_if<MayFollow>(&*tell)) {
        std::shared_ptr<Pending> const of = pending(follow->number);
        send(Judged { follow->question, of && of->preflight_refusal ? of->preflight_refusal(follow->result.is) : std::optional<std::string>(page_gone) });
    } else if (auto* const step = std::get_if<BodyStep>(&*tell)) {
        std::shared_ptr<Pending> const of = pending(step->number);
        if (!of || !of->tap)
            return;
        switch (step->what) {
        case BodyStep::What::Request: of->tap->request(step->url.is); break;
        case BodyStep::What::Begin: of->tap->begin(std::move(step->encoding), std::move(step->policies)); break;
        case BodyStep::What::Piece: of->tap->append(step->piece.data(), step->piece.size()); break;
        case BodyStep::What::Silence: of->tap->silence(); break;
        case BodyStep::What::End: of->tap->end(); break;
        }
    } else if (auto* const taken = std::get_if<Taken>(&*tell)) {
        if (std::shared_ptr<Pending> const of = pending(taken->number); of && of->taken) {
            of->taken->set(taken->download, std::move(taken->name));
            if (m_wake)
                m_wake();
        }
    } else if (auto const* const opened = std::get_if<SocketOpen>(&*tell)) {
        if (std::shared_ptr<Socket> const on = socket_of(opened->number))
            on->hear(*opened);
    } else if (auto* const message = std::get_if<SocketMessage>(&*tell)) {
        if (std::shared_ptr<Socket> const on = socket_of(message->number))
            on->hear(std::move(*message));
    } else if (auto const* const sent = std::get_if<SocketSent>(&*tell)) {
        if (std::shared_ptr<Socket> const on = socket_of(sent->number))
            on->hear(*sent);
    } else if (auto const* const failed = std::get_if<SocketFailed>(&*tell)) {
        if (std::shared_ptr<Socket> const on = socket_of(failed->number))
            on->hear(*failed);
    } else if (auto const* const closed = std::get_if<SocketClosed>(&*tell)) {
        if (std::shared_ptr<Socket> const on = socket_of(closed->number, true))
            on->hear(*closed);
    }
}

std::uint64_t AskingLoader::group_of(std::shared_ptr<net::Stopper> const& stopper, bool& made)
{
    made = false;
    if (!stopper)
        return never_stopped;
    if (stopper->stopped())
        return stopped_already;
    std::vector<Group> over; // ended with no lock held: a stopper has its own
    std::lock_guard<std::mutex> const lock(m_mutex);
    for (auto it = m_groups.begin(); it != m_groups.end();) {
        if (it->second.cut->done()) {
            over.push_back(std::move(it->second));
            it = m_groups.erase(it);
        } else {
            ++it;
        }
    }
    for (std::size_t i = m_more_groups.size(); i-- > 0;) {
        if (m_more_groups[i].cut->done()) {
            over.push_back(std::move(m_more_groups[i]));
            m_more_groups.erase(m_more_groups.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }
    if (auto const found = m_groups.find(stopper.get()); found != m_groups.end())
        return found->second.number;
    made = true;
    return ++m_last;
}

void AskingLoader::follow(std::uint64_t number, std::shared_ptr<net::Stopper> const& stopper)
{
    // (Stopped meanwhile, it says so here and now.)
    Group group { number, std::make_unique<net::Stopper::Cut>(stopper, [weak = weak_from_this(), number] {
                     if (std::shared_ptr<AskingLoader> const self = weak.lock())
                         self->send(Stop { number });
                 }) };
    std::unique_lock<std::mutex> lock(m_mutex);
    // (Another thread's request may have been first: both groups are followed.)
    auto const [entry, entered] = m_groups.try_emplace(stopper.get(), std::move(group));
    if (!entered)
        m_more_groups.push_back(std::move(group));
}

std::shared_ptr<net::FetchTicket> AskingLoader::ask(Begin ask, Pending pending)
{
    net::RequestOwner const owner = net::current_request_owner();
    bool made = false;
    ask.owner = said_of(owner);
    ask.guard = said_of(pending.guard);
    ask.stops_with = group_of(owner.stop, made);
    std::shared_ptr<net::FetchTicket> const ticket = pending.ticket;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        ask.number = ++m_last;
        m_pending.emplace(ask.number, std::make_shared<Pending>(std::move(pending)));
    }
    std::uint64_t const group = ask.stops_with;
    send(ask);
    if (made)
        follow(group, owner.stop);
    return ticket;
}

net::FetchResult AskingLoader::load(net::Url const& url, std::string const& referrer, bool bypass_cache, std::string_view)
{
    Begin ask;
    ask.way = Way::Document;
    ask.url.is = url;
    ask.referrer = referrer;
    ask.bypass_cache = bypass_cache;
    return answer(std::move(ask), {});
}

std::string AskingLoader::ahead_key(net::Url const& url, net::ResourceKind kind)
{
    return std::to_string(static_cast<unsigned>(kind)) + ' ' + url.serialize(true);
}

namespace {
thread_local bool frame_may_go_now = false;
}

FrameMayGo::FrameMayGo()
    : m_before(std::exchange(frame_may_go_now, true))
{
}

FrameMayGo::~FrameMayGo() { frame_may_go_now = m_before; }

bool FrameMayGo::now() { return frame_may_go_now; }

net::FetchResult AskingLoader::load_subresource(net::Url const& url, net::Url const& first_party, std::string const& referrer, net::ResourceKind kind,
    net::RequestGuard const& guard, std::string_view)
{
    if (url.scheme == k_pdf_scheme) {
        std::shared_ptr<net::FetchTicket> drawn;
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            if (auto const found = m_ahead.find(ahead_key(url, kind)); found != m_ahead.end()) {
                drawn = std::move(found->second);
                m_ahead.erase(found);
            }
        }
        return drawn ? drawn->take() : serve_pdf_resource(url, first_party, "GET", {}).value_or(net::FetchResult {});
    }
    Begin ask;
    ask.way = Way::Subresource;
    ask.url.is = url;
    ask.first_party.is = first_party;
    ask.referrer = referrer;
    ask.kind.is = kind;
    ask.frame_may_go = kind == net::ResourceKind::Subdocument && FrameMayGo::now();
    Pending of;
    of.guard = guard;
    return answer(std::move(ask), std::move(of));
}

net::FetchResult AskingLoader::load_frame(net::Url const& url, net::Url const& first_party, std::string const& referrer, net::RequestGuard const& guard,
    std::string_view container, std::shared_ptr<net::BodySink> sink)
{
    if (!sink)
        return load_subresource(url, first_party, referrer, net::ResourceKind::Subdocument, guard, container);
    Begin ask;
    ask.way = Way::Frame;
    ask.url.is = url;
    ask.first_party.is = first_party;
    ask.referrer = referrer;
    ask.kind.is = net::ResourceKind::Subdocument;
    ask.frame_may_go = FrameMayGo::now();
    Pending of;
    of.guard = guard;
    if (auto const* const saved = dynamic_cast<SavedThere const*>(sink.get())) {
        ask.files = Files::Saved;
        of.taken = saved->taken;
    } else {
        ask.files = Files::Refused;
    }
    return answer(std::move(ask), std::move(of));
}

std::shared_ptr<net::FetchTicket> AskingLoader::prefetch(net::Url const& url, net::Url const& first_party, std::string const& referrer,
    net::ResourceKind kind, std::string_view, std::function<void(net::FetchResult const&)> arrived)
{
    bool const pdf = url.scheme == k_pdf_scheme;
    if (!pdf && url.scheme != "http" && url.scheme != "https")
        return nullptr;
    std::string const key = ahead_key(url, kind);
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        // On its way already. (One that has come is only kept here for a
        // PDF's pages: whether it is still there to be had, the window's
        // side knows.)
        if (auto const found = m_ahead.find(key); found != m_ahead.end() && (pdf || !found->second->done()))
            return found->second;
        std::erase_if(m_ahead, [pdf](auto const& one) { return !pdf && one.second->done() && !one.first.contains(k_pdf_scheme); });
    }
    std::shared_ptr<net::FetchTicket> ticket;
    if (pdf) {
        ticket = m_drawing.submit([url, first_party, arrived = std::move(arrived)] {
            net::FetchResult result = serve_pdf_resource(url, first_party, "GET", {}).value_or(net::FetchResult {});
            if (arrived)
                arrived(result);
            return result;
        });
    } else {
        Begin ask;
        ask.way = Way::Prefetch;
        ask.url.is = url;
        ask.first_party.is = first_party;
        ask.referrer = referrer;
        ask.kind.is = kind;
        ask.given_ahead = static_cast<bool>(arrived);
        Pending of;
        of.arrived = std::move(arrived);
        ticket = this->ask(std::move(ask), std::move(of));
    }
    std::lock_guard<std::mutex> const lock(m_mutex);
    m_ahead.insert_or_assign(key, ticket);
    return ticket;
}

bool AskingLoader::ahead_pending(net::Url const& url, net::ResourceKind kind, std::string_view)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    auto const found = m_ahead.find(ahead_key(url, kind));
    return found != m_ahead.end() && !found->second->done();
}

bool AskingLoader::fetch_in_background(net::Url const& url, net::Url const& first_party, std::string const& referrer, net::ResourceKind kind,
    std::string_view, std::function<void(net::FetchResult const&)> done)
{
    Begin ask;
    ask.way = Way::Background;
    ask.url.is = url;
    ask.first_party.is = first_party;
    ask.referrer = referrer;
    ask.kind.is = kind;
    Pending of;
    of.done = std::move(done);
    this->ask(std::move(ask), std::move(of));
    return true;
}

bool AskingLoader::load_resource_in_background(net::Url const& url, net::Url const& first_party, std::string const& referrer,
    net::ResourceRequest const& request, net::RequestGuard const& guard, std::string_view, std::function<void(net::FetchResult const&)> done)
{
    Begin ask;
    ask.way = Way::ResourceInBackground;
    ask.url.is = url;
    ask.first_party.is = first_party;
    ask.referrer = referrer;
    ask.request = Request { request };
    Pending of;
    of.guard = guard;
    of.preflight_refusal = request.preflight_refusal;
    of.done = std::move(done);
    if (request.outlives_page || request.beacon)
        of.kept = shared_from_this();
    this->ask(std::move(ask), std::move(of));
    return true;
}

net::FetchResult AskingLoader::load_resource(net::Url const& url, net::Url const& first_party, std::string const& referrer,
    net::ResourceRequest const& request, net::RequestGuard const& guard, std::string_view)
{
    if (std::optional<net::FetchResult> drawn = serve_pdf_resource(url, first_party, request.method, request.body))
        return std::move(*drawn);
    Begin ask;
    ask.way = Way::Resource;
    ask.url.is = url;
    ask.first_party.is = first_party;
    ask.referrer = referrer;
    ask.request = Request { request };
    Pending of;
    of.guard = guard;
    of.preflight_refusal = request.preflight_refusal;
    if (request.outlives_page || request.beacon)
        of.kept = shared_from_this();
    return answer(std::move(ask), std::move(of));
}

void AskingLoader::preconnect(net::Url const& url, net::Url const& first_party, bool name_only, std::string_view)
{
    if (url.scheme == "http" || url.scheme == "https")
        send(Preconnect { Place { url }, Place { first_party }, name_only });
}

net::FetchResult AskingLoader::submit(net::Url const& url, std::string const& referrer, PostedForm const& form, std::string_view)
{
    Begin ask;
    ask.way = Way::Post;
    ask.url.is = url;
    ask.referrer = referrer;
    ask.form = form;
    return answer(std::move(ask), {});
}

net::FetchResult AskingLoader::submit_in_frame(net::Url const& url, net::Url const& first_party, std::string const& referrer, PostedForm const& form,
    net::ResourceKind kind, net::RequestGuard const& guard, std::string_view)
{
    Begin ask;
    ask.way = Way::PostInFrame;
    ask.url.is = url;
    ask.first_party.is = first_party;
    ask.referrer = referrer;
    ask.form = form;
    ask.kind.is = kind;
    ask.frame_may_go = kind == net::ResourceKind::Subdocument && FrameMayGo::now();
    Pending of;
    of.guard = guard;
    return answer(std::move(ask), std::move(of));
}

std::shared_ptr<net::FetchTicket> AskingLoader::submit_ahead(net::Url const& url, std::string const& referrer, PostedForm const& form, std::string_view)
{
    if (url.scheme != "http" && url.scheme != "https")
        return nullptr;
    Begin ask;
    ask.way = Way::PostAhead;
    ask.url.is = url;
    ask.referrer = referrer;
    ask.form = form;
    return this->ask(std::move(ask), {});
}

std::shared_ptr<net::FetchTicket> AskingLoader::load_ahead(net::Url const& url, std::string const& referrer, bool bypass_cache,
    std::string_view container, std::shared_ptr<net::BodyTap> tap)
{
    return load_ahead_into(url, referrer, bypass_cache, container, std::move(tap), nullptr);
}

std::shared_ptr<net::FetchTicket> AskingLoader::load_ahead_into(net::Url const& url, std::string const& referrer, bool bypass_cache, std::string_view,
    std::shared_ptr<net::BodyTap> tap, std::shared_ptr<net::BodySink> sink)
{
    if (url.scheme != "http" && url.scheme != "https")
        return nullptr;
    Begin ask;
    ask.way = Way::DocumentAhead;
    ask.url.is = url;
    ask.referrer = referrer;
    ask.bypass_cache = bypass_cache;
    ask.as_it_arrives = tap != nullptr;
    Pending of;
    of.tap = std::move(tap);
    if (auto const* const saved = dynamic_cast<SavedThere const*>(sink.get())) {
        ask.files = Files::Saved;
        of.taken = saved->taken;
    }
    return this->ask(std::move(ask), std::move(of));
}

std::shared_ptr<net::FetchTicket> AskingLoader::load_handed(std::uint64_t number, std::shared_ptr<net::BodyTap> tap)
{
    Begin ask;
    ask.way = Way::Handed;
    ask.handed = number;
    ask.as_it_arrives = tap != nullptr;
    Pending of;
    of.tap = std::move(tap);
    return this->ask(std::move(ask), std::move(of));
}

std::shared_ptr<net::WebSocket> AskingLoader::open_websocket(net::WebSocket::Request request, net::WebSocket::Events events, net::Url const& first_party,
    net::RequestGuard const& guard, std::string&, std::string_view)
{
    OpenSocket ask;
    ask.url.is = std::move(request.url);
    ask.protocols = std::move(request.protocols);
    ask.origin = std::move(request.origin);
    ask.first_party.is = first_party;
    ask.guard = said_of(guard);
    ask.owner = said_of(net::current_request_owner());
    std::shared_ptr<net::Backlog> const backlog = events.backlog;
    std::shared_ptr<Socket> opened;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        ask.number = ++m_last;
        opened = std::make_shared<Socket>(weak_from_this(), ask.number, std::move(events));
        m_sockets.emplace(ask.number, opened);
        // (For the questions about it, until it is over.)
        auto questions = std::make_shared<Pending>();
        questions->guard = guard;
        m_pending.emplace(ask.number, std::move(questions));
    }
    if (backlog) {
        backlog->set_on_take([weak = std::weak_ptr<Socket>(opened)](std::size_t bytes) {
            if (std::shared_ptr<Socket> const on = weak.lock())
                on->took(bytes);
        });
    }
    send(ask);
    return opened;
}

Loader::Cleared AskingLoader::clear_data(std::int64_t since, bool cookies, bool cache)
{
    return m_beside ? m_beside->clear_data(since, cookies, cache) : Cleared {};
}
std::size_t AskingLoader::blocked_requests() const { return m_beside ? m_beside->blocked_requests() : 0; }
std::size_t AskingLoader::blocked_requests_for(std::string_view host) const { return m_beside ? m_beside->blocked_requests_for(host) : 0; }
bool AskingLoader::requires_https(std::string_view host) const { return m_beside && m_beside->requires_https(host); }
std::vector<Loader::SiteCookie> AskingLoader::site_cookies(std::string_view host, std::string_view container)
{
    return m_beside ? m_beside->site_cookies(host, container) : std::vector<SiteCookie> {};
}
std::size_t AskingLoader::remove_site_cookies(std::string_view host, std::string_view container, std::string_view name, std::string_view domain,
    std::string_view path)
{
    return m_beside ? m_beside->remove_site_cookies(host, container, name, domain, path) : 0;
}
std::vector<std::string> AskingLoader::cookie_containers() const
{
    return m_beside ? m_beside->cookie_containers() : Loader::cookie_containers();
}

}
