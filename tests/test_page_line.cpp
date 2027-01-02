// What a page in a process of its own and the window say to each other
// (ui/PageLine.h): every question finds its own answer, from any thread and in
// any order, and nobody is left waiting once the line is over.
#include "Test.h"

#include "auth/Client.h"
#include "core/Wire.h"
#include "gpu/MadePictures.h"
#include "ui/PageLine.h"
#include "ui/PageLineWords.h"

#include <atomic>
#include <chrono>
#include <fcntl.h>
#include <string>
#include <thread>
#include <unistd.h>

using namespace sashfold;
using namespace sashfold::ui;
using line::Line;
using line::Word;

namespace {

std::vector<std::uint8_t> bytes_of(std::string const& text) { return { text.begin(), text.end() }; }
std::string text_of(std::vector<std::uint8_t> const& bytes) { return { bytes.begin(), bytes.end() }; }

struct Both {
    std::unique_ptr<Line> page;
    std::unique_ptr<Line> window;
    Both()
    {
        auto ends = platform::MessagePipe::ends();
        page = std::make_unique<Line>(std::move(ends->first));
        window = std::make_unique<Line>(std::move(ends->second));
    }
};

// What is said arrives as it was said.
void test_said()
{
    Both both;
    CHECK(both.page->say(Word::Said, 7, bytes_of("hello")));
    CHECK(both.page->say(Word::Ended));
    auto const first = both.window->next();
    auto const second = both.window->next();
    CHECK(first && first->word == Word::Said && first->of == 7 && first->number == 0 && text_of(first->bytes) == "hello");
    CHECK(second && second->word == Word::Ended && second->bytes.empty());
}

// Answers find their questions whatever order they come in.
void test_answers()
{
    Both both;
    std::thread reads([&] {
        while (both.page->next()) { }
    });
    std::thread answers([&] {
        // Two at a time, the second first.
        for (int i = 0; i < 100; ++i) {
            auto const one = both.window->next();
            auto const two = both.window->next();
            if (!one || !two)
                return;
            for (auto const* asked : { &*two, &*one })
                both.window->answer(asked->number, bytes_of("re " + text_of(asked->bytes)));
        }
    });
    std::atomic<int> right = 0;
    std::vector<std::thread> asking;
    for (int thread = 0; thread < 2; ++thread) {
        asking.emplace_back([&, thread] {
            for (int i = 0; i < 100; ++i) {
                std::string const mine = std::to_string(thread) + "/" + std::to_string(i);
                Line::Answered const answer = both.page->ask(Word::AskProfile, 0, bytes_of(mine));
                right += answer.there && text_of(answer.bytes) == "re " + mine;
            }
        });
    }
    for (std::thread& one : asking)
        one.join();
    answers.join();
    CHECK_EQ(right.load(), 200);
    both.window->end();
    reads.join();
}

// A question ends with the line, or when it is given up.
void test_given_up()
{
    Both both;
    std::thread reads([&] {
        while (both.page->next()) { }
    });
    std::atomic<bool> enough = false;
    std::thread gives_up([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        enough = true;
    });
    CHECK(!both.page->ask(Word::AskReader, 0, {}, [&] { return enough.load(); }).there);
    gives_up.join();
    // (Its answer, come too late, is nobody's.)
    auto const late = both.window->next();
    CHECK(late && late->word == Word::AskReader);
    CHECK(both.window->answer(late->number, bytes_of("late")));
    std::thread ends([&] {
        both.window->next();
        both.window->end();
    });
    CHECK(!both.page->ask(Word::AskFiles).there);
    ends.join();
    reads.join();
    CHECK(!both.page->ask(Word::AskFiles).there);
    CHECK(!both.page->say(Word::Said));
}

// More files than one message may have.
void test_many_files()
{
    Both both;
    int const file = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    std::vector<int> const files(200, file);
    CHECK(both.page->say(Word::Drawn, 0, bytes_of("many"), files));
    CHECK(both.page->say(Word::Drawn, 0, bytes_of("none")));
    auto const many = both.window->next();
    auto const none = both.window->next();
    CHECK(many && many->files.size() == 200 && text_of(many->bytes) == "many");
    CHECK(none && none->files.empty() && text_of(none->bytes) == "none");
    ::close(file);
}

// What is no message ends it.
void test_lies()
{
    auto ends = platform::MessagePipe::ends();
    platform::MessagePipe raw(std::move(ends->first));
    Line window(std::move(ends->second));
    std::vector<std::uint8_t> bytes(17, 0);
    bytes[0] = 250; // no such word
    raw.send(bytes);
    CHECK(!window.next());
    CHECK(!window.say(Word::End));

    auto again = platform::MessagePipe::ends();
    platform::MessagePipe brief(std::move(again->first));
    Line other(std::move(again->second));
    brief.send(bytes_of("short"));
    CHECK(!other.next());
}

// Strands keep the order of one thing, and let others past.
void test_strands()
{
    std::mutex mutex;
    std::string order;
    std::atomic<bool> other_done = false;
    std::atomic<int> done = 0;
    {
        line::Strands strands(2);
        strands.submit(1, [&] {
            auto const until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (!other_done && std::chrono::steady_clock::now() < until)
                std::this_thread::yield();
            std::lock_guard<std::mutex> const lock(mutex);
            order += other_done ? 'a' : '?';
            ++done;
        });
        for (char const next : { 'b', 'c', 'd' }) {
            strands.submit(1, [&, next] {
                std::lock_guard<std::mutex> const lock(mutex);
                order += next;
                ++done;
            });
        }
        strands.submit(2, [&] {
            other_done = true;
            ++done;
        });
        auto const until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (done < 5 && std::chrono::steady_clock::now() < until)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK_EQ(order, std::string("abcd"));
}

// A security key's ceremony crosses, without the key's place on this machine.
void test_key()
{
    auth::Request request;
    request.operation = auth::Operation::Create;
    request.rp_id = "example.org";
    request.client_data_hash[3] = 9;
    request.algorithms = { -7, -257 };
    request.credentials = { { { 1, 2, 3 }, { "usb" } } };
    request.attestation = auth::AttestationConveyance::Direct;
    request.extensions.prf_eval_by_credential.push_back({ { 5 }, { { 6 }, std::vector<std::uint8_t> { 7 } } });
    request.timeout = std::chrono::milliseconds(1234);
    WireWriter writer;
    writer(request);
    std::vector<std::uint8_t> const bytes = writer.take();
    auth::Request read;
    WireReader reader(bytes.data(), bytes.size());
    reader(read);
    CHECK(reader.whole());
    CHECK(read.operation == auth::Operation::Create && read.rp_id == "example.org" && read.client_data_hash == request.client_data_hash);
    CHECK(read.algorithms == request.algorithms && read.credentials == request.credentials);
    CHECK(read.attestation == auth::AttestationConveyance::Direct && read.timeout.count() == 1234);
    CHECK(read.extensions.prf_eval_by_credential.size() == 1 && read.extensions.prf_eval_by_credential[0].second.second.has_value());

    auth::Outcome outcome;
    outcome.result.emplace();
    outcome.result->signature = { 4, 4 };
    outcome.result->device_path = "/dev/hidraw3";
    WireWriter said;
    said(outcome);
    std::vector<std::uint8_t> const told = said.take();
    auth::Outcome heard;
    WireReader hears(told.data(), told.size());
    hears(heard);
    CHECK(hears.whole() && heard.result && !heard.error && heard.result->signature == outcome.result->signature);
    CHECK(heard.result->device_path.empty());
}

// A process of pages can say no number of another's picture.
void test_pictures()
{
    auto const window = std::make_shared<gpu::MadePictures>();
    int owner = 0;
    window->set_maker(&owner, {}, [](gpu::MadePictures::Kind, int width, int height, gpu::SharedPlanes::Plane& into) {
        into.descriptor = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        into.allocation_size = static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) * 4u;
        into.width = width;
        into.height = height;
        return true;
    });
    auto const one = std::make_shared<gpu::MadePictures>(window);
    auto const two = std::make_shared<gpu::MadePictures>(window);
    // The page's side of `one`.
    auto const page = std::make_shared<gpu::MadePictures>();
    page->ask_elsewhere([one](gpu::MadePictures::Kind kind, gpu::DeviceIdentity const& device, int width, int height,
                            gpu::SharedPlanes::Plane& into) { return one->make(kind, device, width, height, into); },
        [one](std::uint64_t number) { one->done(number); });
    std::shared_ptr<gpu::SharedImage const> image = page->image({}, 64, 32);
    CHECK(image != nullptr);
    CHECK_EQ(one->counts().pictures, 1u);
    CHECK_EQ(two->counts().pictures, 0u);
    CHECK_EQ(window->counts().pictures, 0u);
    CHECK(one->image_said(image->number) != nullptr);
    CHECK(two->image_said(image->number) == nullptr);
    image.reset();
    CHECK_EQ(one->counts().pictures, 0u);
}

// What the messages carry reads back as it was written, and a message that is
// cut short or says what there is not is no message.
void test_words()
{
    line::Turn turn;
    turn.news = std::vector<std::uint8_t> { 3, 1, 4 };
    turn.a_move = true;
    turn.rect = { 1, 2, 300, 400 };
    turn.zooms = line::Turn::Zooms { { { "a.test", 2 } }, -1 };
    turn.clock = 12.5;
    std::vector<std::uint8_t> bytes = line::written(turn);
    std::optional<line::Turn> const back = line::read<line::Turn>(bytes);
    CHECK(back && back->news == turn.news && back->a_move && back->rect.width == 300 && back->zooms && back->zooms->sites.at("a.test") == 2
        && back->clock == 12.5);
    bytes.pop_back();
    CHECK(!line::read<line::Turn>(bytes));

    line::Looks looks;
    looks.languages = { "de-DE", "en" };
    looks.caret_half_ms = 500;
    std::optional<line::Looks> const seen = line::read<line::Looks>(line::written(looks));
    CHECK(seen && seen->languages == looks.languages && seen->caret_half_ms == 500 && seen->caret_timeout_ms == -1);

    line::LinkOver over { { 7, 3 }, true };
    std::optional<line::LinkOver> const closed = line::read<line::LinkOver>(line::written(over));
    CHECK(closed && closed->of.engine == 7 && closed->of.number == 3 && closed->opened);
    line::Beginning tied;
    tied.opener = line::LinkWith { { 1, 2 }, true, { {}, "https://example.org", 2, true, false, true, false } };
    tied.opened = { line::LinkWith { { 3, 4 }, false, {} }, line::LinkWith { { 3, 5 }, true, { {}, "", 0, false, true, false, true } } };
    bytes = line::written(tied);
    std::optional<line::Beginning> const ties = line::read<line::Beginning>(bytes);
    CHECK(ties && line::written(*ties) == bytes && ties->opener && ties->opener->is.number == 2 && ties->opener->away && ties->opened.size() == 2 && ties->opened[1].is.number == 5);
    CHECK(ties->opener->state.opener_origin == "https://example.org" && ties->opener->state.opener_policy == 2 && ties->opener->state.severed
        && !ties->opener->state.disowned && ties->opener->state.closed && ties->opened[1].state.disowned && ties->opened[1].state.opener_gone);

    // What is posted to a port in another process.
    sashfold::bindings::PortDeed const posted { { { 2, 9 }, 1 }, false, { 1, 2, 3 }, { { { 2, 10 }, 0 } } };
    bytes = line::written(posted);
    std::optional<sashfold::bindings::PortDeed> const came = line::read<sashfold::bindings::PortDeed>(bytes);
    CHECK(came && line::written(*came) == bytes && came->to.of.number == 9 && came->to.end == 1 && came->ports.size() == 1 && came->ports[0].of.number == 10);
    bytes.pop_back();
    CHECK(!line::read<sashfold::bindings::PortDeed>(bytes));

    line::Rows rows;
    rows.of.push_back({ "abc", "Abc", { { "\"a\"", "A", false, true, true, { { "1", "B", true, false, false, {} } } } } });
    bytes = line::written(rows);
    std::optional<line::Rows> const shown = line::read<line::Rows>(bytes);
    CHECK(shown && line::written(*shown) == bytes && shown->of.at(0).rows.at(0).under.at(0).separator);
    line::FileIs none;
    CHECK(line::read<line::FileIs>(line::written(none)) && !line::read<line::FileIs>(line::written(none))->bytes);
    none.bytes.emplace();
    CHECK(line::read<line::FileIs>(line::written(none))->bytes); // an empty file is one

    line::Sound const sound { line::Sound::What::Volume, 0.5, {} };
    bytes = line::written(sound);
    std::optional<line::Sound> const heard = line::read<line::Sound>(bytes);
    CHECK(heard && heard->what == line::Sound::What::Volume && heard->value == 0.5);
    bytes[0] = 200;
    CHECK(!line::read<line::Sound>(bytes));

    bytes = line::written(line::JobIs { platform::PrintRequest::Outcome::Cancelled });
    std::optional<line::JobIs> const went = line::read<line::JobIs>(bytes);
    CHECK(went && went->is == platform::PrintRequest::Outcome::Cancelled);
    bytes[0] = 99;
    CHECK(!line::read<line::JobIs>(bytes));
}

}

int main()
{
    test_words();
    test_said();
    test_answers();
    test_given_up();
    test_many_files();
    test_lies();
    test_strands();
    test_key();
    test_pictures();
    return test::report("page_line");
}
