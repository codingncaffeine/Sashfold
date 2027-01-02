#include "Test.h"
#include "TestDecoder.h"

#include "core/Base64.h"
#include "gpu/FramePlan.h"
#include "gpu/raster/DrawnPicture.h"
#ifdef SASHFOLD_VULKAN
#include "gpu/raster/VulkanPagePainter.h"
#include "gpu/vulkan/Compositor.h"
#endif
#include "media/VideoPipeline.h"
#include "net/Url.h"
#include "ui/Browser.h"
#include "ui/PageAsks.h"
#include "ui/Theme.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Each tab's page in an engine on a thread of its own: what the window's
// thread calls — the shell that keeps the chrome — is never held by a page,
// two pages run at the same time, what the reader does to a page still
// reaches it, and a page's video plays on while the page is busy.

using namespace sashfold;

namespace {

using steady = std::chrono::steady_clock;

double ms_since(steady::time_point from)
{
    return std::chrono::duration<double, std::milli>(steady::now() - from).count();
}

net::Url url_of(std::string_view text)
{
    std::optional<net::Url> const url = net::parse_url(text);
    if (!url)
        std::abort();
    return *url;
}

// How long a busy page's script holds its thread.
constexpr int busy_ms = 800;

// How long the page that plays a video keeps its thread while it plays.
constexpr int video_busy_ms = 600;

// A page by its path: /busy spins for busy_ms in a timer and then says
// done; /click says clicked when it is clicked; /green is a green page;
// /video plays the stream it is given through a MediaSource, says playing
// when it does, and a moment after it is pressed spins for video_busy_ms
// before it says done.
struct Pages final : ui::Loader {
    std::string video_stream; // base64, for /video

    net::FetchResult load(net::Url const& url, std::string const&, bool, std::string_view) override
    {
        std::string html;
        std::string const path = url.serialize_path();
        if (path.find("video") != std::string::npos) {
            html = "<title>video</title><body style='margin:0;background:rgb(0,0,160)'>"
                   "<video id=v style='display:block;width:320px;height:180px'></video><script>"
                   "var v = document.getElementById('v'), ms = new MediaSource();"
                   "ms.addEventListener('sourceopen', function () {"
                   "  var sb = ms.addSourceBuffer('video/webm; codecs=\"vp9\"');"
                   "  sb.addEventListener('updateend', function () { ms.endOfStream(); }, { once: true });"
                   "  sb.appendBuffer(Uint8Array.from(atob('"
                + video_stream
                + "'), function (c) { return c.charCodeAt(0); }));"
                  "}, { once: true });"
                  "v.src = URL.createObjectURL(ms);"
                  "v.addEventListener('playing', function () {"
                  "  document.title = 'playing';"
                  "}, { once: true });"
                  "document.addEventListener('mousedown', function () { setTimeout(function () { var until = Date.now() + "
                + std::to_string(video_busy_ms)
                + "; while (Date.now() < until) { } document.title = 'done'; }, 120); }, { once: true });"
                  "v.play();</script>";
        } else if (path.find("slide") != std::string::npos) {
            // A box an animation slides to and fro, on a page that says so
            // once the animation runs, and a moment after it is pressed spins.
            html = "<title>slide</title><style>@keyframes slide { from { transform: translateX(0) } to { transform: translateX(400px) } }"
                   "#box { width: 60px; height: 60px; background: rgb(250,200,0); animation: slide 1.5s linear infinite alternate }</style>"
                   "<body style='margin:0;background:rgb(0,0,160)'><div id=box></div><p style='margin:0;height:40px;background:rgb(0,90,0)'>under</p><script>"
                   "document.getElementById('box').addEventListener('animationstart', function () {"
                   "  setTimeout(function () { document.title = 'moving'; }, 100);"
                   "}, { once: true });"
                   "document.addEventListener('mousedown', function () { setTimeout(function () { var until = Date.now() + "
                + std::to_string(video_busy_ms)
                + "; while (Date.now() < until) { } document.title = 'done'; }, 120); }, { once: true });</script>";
        } else if (path.find("canvas") != std::string::npos) {
            // A canvas a script draws on at every frame: a box that goes
            // from left to right on nothing, so the page shows through the
            // rest of it. "scaled": the canvas is shown at twice its size.
            // "over": a box of the page lies over it, where its box passes.
            bool const scaled = path.find("scaled") != std::string::npos;
            html = "<title>canvas</title><body style='margin:0;background:rgb(0,0,160)'>"
                   "<canvas id=c width=200 height=100 style='display:block"
                + std::string(scaled ? ";width:400px;height:200px" : "")
                + "'></canvas><p style='margin:0;height:40px;background:rgb(0,90,0)'>under</p>"
                + std::string(path.find("over") != std::string::npos
                        ? "<div style='position:absolute;left:150px;top:50px;width:30px;height:20px;background:rgb(200,0,200)'></div>"
                        : "")
                + "<script>var c = document.getElementById('c'), g = c.getContext('2d'), n = 0;"
                  "function one() { g.clearRect(0, 0, 200, 100); g.fillStyle = 'rgb(250,200,0)'; g.fillRect((n++ * 3) % 150, 40, 40, 40);"
                  "  if (n == 4) document.title = 'drawing'; requestAnimationFrame(one); }"
                  "requestAnimationFrame(one);</script>";
        } else if (path.find("choose") != std::string::npos) {
            // A list to choose from, at the page's corner.
            html = "<title>choose</title><body style='margin:0;background:rgb(0,0,160)'>"
                   "<select style='font-size:20px'><option>one<option>two<option>three<option>four</select>";
        } else if (path.find("lines") != std::string::npos) {
            // The same box with its rows as lines of its own: each a block
            // set in a line, one line to a row.
            html = "<title>list</title><body style='margin:0;background:rgb(0,0,160)'>"
                   "<div id=box style='width:300px;height:200px;overflow:auto;background:rgb(240,240,240);font-size:0;line-height:0'>";
            for (int row = 0; row < 40; ++row)
                html += "<span style='display:inline-block;vertical-align:top;width:280px;height:50px;font-size:16px;line-height:50px;background:rgb("
                    + std::to_string(40 + row * 5) + "," + std::to_string(250 - row * 6) + ",120)'>row " + std::to_string(row) + "</span><br>";
            html += "</div><p style='margin:0;height:40px;background:rgb(0,90,0)'>under</p><script>"
                    "setTimeout(function () { document.title = 'ready';"
                    "  setTimeout(function () { var until = Date.now() + "
                + std::to_string(video_busy_ms)
                + "; while (Date.now() < until) { } document.title = 'done'; }, 400); }, 200);</script>";
        } else if (path.find("list") != std::string::npos) {
            // A box that scrolls, a color to every row in it, on a page that
            // says when it is ready and four tenths of a second later spins.
            html = "<title>list</title><body style='margin:0;background:rgb(0,0,160)'>"
                   "<div id=box style='width:300px;height:200px;overflow:auto;background:rgb(240,240,240)'>";
            for (int row = 0; row < 40; ++row)
                html += "<p style='margin:0;height:50px;background:rgb(" + std::to_string(40 + row * 5) + "," + std::to_string(250 - row * 6) + ",120)'>row "
                    + std::to_string(row) + "</p>";
            html += "</div><p style='margin:0;height:40px;background:rgb(0,90,0)'>under</p><script>"
                    "setTimeout(function () { document.title = 'ready';"
                    "  setTimeout(function () { var until = Date.now() + "
                + std::to_string(video_busy_ms)
                + "; while (Date.now() < until) { } document.title = 'done'; }, 400); }, 200);</script>";
        } else if (path.find("spin") != std::string::npos) {
            // A script that never ends, begun a moment after the page says
            // it is about to.
            html = "<title>spin</title><script>setTimeout(function () { document.title = 'spinning'; setTimeout(function () { for (;;) { } }, 50); }, 100);</script>";
        } else if (path.find("busy") != std::string::npos) {
            // (A moment after it is shown, so that it is seen waiting first.)
            html = "<title>busy</title><script>setTimeout(function () { var until = Date.now() + " + std::to_string(busy_ms)
                + "; while (Date.now() < until) { } document.title = 'done'; }, 150);</script>";
        } else if (path.find("tall") != std::string::npos) {
            // Taller than any window, a color to every row, under a
            // translucent bar that stays where it is.
            html = "<title>tall</title><body style='margin:0'>"
                   "<div style='position:fixed;top:0;left:0;right:0;height:40px;background:rgba(20,40,90,.7)'>bar</div>";
            if (path.find("tangled") != std::string::npos)
                html += "<div style='position:absolute;z-index:5;left:60px;top:10px;width:90px;height:4000px;border-radius:30px;background:rgba(200,30,30,.5)'>over</div>";
            for (int row = 0; row < 60; ++row)
                html += "<p style='margin:0;height:90px;background:rgb(" + std::to_string(40 + row * 3) + "," + std::to_string(250 - row * 4) + ",120)'>row "
                    + std::to_string(row) + "</p>";
        } else if (path.find("click") != std::string::npos) {
            html = "<title>waiting</title><body style='margin:0'>"
                   "<div style='width:400px;height:300px' onclick=\"document.title = 'clicked'\">press</div>";
        } else {
            html = "<title>green</title><body style='margin:0;background:rgb(0,128,0)'><p>green</p>";
        }
        net::FetchResponse response;
        response.status = 200;
        response.status_text = "OK";
        response.headers.push_back({ "Content-Type", "text/html" });
        response.body.assign(html.begin(), html.end());
        response.final_url = url;
        return { std::move(response), "" };
    }
};

// What the window's loop is, for a test: the shell hears its pages and
// takes its steps until something is so, woken by the pages' threads.
struct Loop {
    std::mutex mutex;
    std::condition_variable woken;
    bool wake = false;

    std::function<void()> waker()
    {
        return [this] {
            {
                std::lock_guard<std::mutex> const lock(mutex);
                wake = true;
            }
            woken.notify_one();
        };
    }

    // True when `so` became true within the time given.
    bool until(ui::Browser& browser, std::function<bool()> const& so, int within_ms = 10000)
    {
        steady::time_point const from = steady::now();
        for (;;) {
            if (browser.load_ready())
                browser.tick();
            browser.run_scripts();
            if (so())
                return true;
            if (ms_since(from) > within_ms)
                return false;
            std::unique_lock<std::mutex> lock(mutex);
            woken.wait_for(lock, std::chrono::milliseconds(5), [this] { return wake; });
            wake = false;
        }
    }
};

platform::KeyEvent chord(char32_t letter)
{
    platform::KeyEvent key;
    key.key = platform::Key::Letter;
    key.letter = letter;
    key.ctrl = true;
    return key;
}

// The control: a shell that is whole is held by the page for as long as its
// script runs — the check below can see a shell that waits.
void test_a_whole_shell_is_held_by_a_busy_page()
{
    Pages pages;
    ui::Browser browser(pages, ui::Theme {}, 800, 600);
    browser.open(url_of("https://busy.test/busy"));
    while (browser.has_pending_load())
        browser.tick();
    CHECK_EQ(browser.page_title(), "busy");
    steady::time_point const from = steady::now();
    while (browser.page_title() != "done" && ms_since(from) < 10000)
        browser.run_scripts();
    CHECK(ms_since(from) >= busy_ms);
}

void test_the_shell_is_not_held_by_a_busy_page()
{
    Pages pages;
    Loop loop;
    ui::Browser browser(pages, ui::Theme {}, 800, 600);
    browser.set_page_threads(loop.waker());
    browser.set_pages_in_engines(true);
    CHECK(browser.page_threads());
    browser.open(url_of("https://busy.test/busy"));
    CHECK(loop.until(browser, [&] { return browser.page_title() == "busy"; }));
    // The page's script now holds the page's thread. Everything the window's
    // loop does in a turn, and what a reader does to the chrome, is done at
    // once all the same: each call is timed, and the longest is a small part
    // of the time the page is busy for.
    steady::time_point const from = steady::now();
    double longest = 0;
    int turns = 0;
    while (browser.page_title() != "done" && ms_since(from) < 10000) {
        steady::time_point const turn = steady::now();
        browser.mouse_move(40 + turns % 50, 20); // along the tab strip
        browser.key_down(chord(U'L')); // the address bar takes the focus
        browser.text_input(U'a');
        if (browser.load_ready())
            browser.tick();
        browser.run_scripts();
        static_cast<void>(browser.cursor());
        static_cast<void>(browser.text_input_area());
        static_cast<void>(browser.window_title());
        static_cast<void>(browser.session_json());
        static_cast<void>(browser.frame());
        longest = std::max(longest, ms_since(turn));
        ++turns;
        std::unique_lock<std::mutex> lock(loop.mutex);
        loop.woken.wait_for(lock, std::chrono::milliseconds(2), [&loop] { return loop.wake; });
        loop.wake = false;
    }
    double const took = ms_since(from);
    CHECK_EQ(browser.page_title(), "done");
    CHECK(turns > 20); // the loop kept turning while the page was busy
    CHECK(longest < busy_ms / 2.0); // and no turn of it waited for the page
    CHECK(took < 10000);
    CHECK(browser.address_focused());
}

// What only the browser's own pages have a reason to ask is done for them and
// not for a page of the web. A tab opened after it says that the window has
// come to both.
void test_a_page_of_the_web_may_not_ask_everything()
{
    Pages pages;
    Loop loop;
    ui::Browser browser(pages, ui::Theme {}, 800, 600);
    browser.set_page_threads(loop.waker());
    browser.set_pages_in_engines(true);
    auto const asks_for = [&](std::string const& container) {
        std::size_t const tabs = browser.tab_count();
        browser.have_page_ask(ui::asks::encode(ui::asks::SetContainers { { { { container, 1, 2, 3, 255, 0, {}, {} } } }, {} }));
        browser.have_page_ask(ui::asks::encode(ui::asks::OpenTab { "about:blank", {}, false }));
        CHECK(loop.until(browser, [&] { return browser.tab_count() > tabs; }));
    };
    browser.open(url_of("https://green.test/green"));
    CHECK(loop.until(browser, [&] { return browser.page_title() == "green"; }));
    asks_for("Web");
    CHECK(browser.containers().empty());
    browser.open(url_of("about:settings"));
    CHECK(loop.until(browser, [&] { return browser.page_title() == "Settings"; }));
    asks_for("Own");
    CHECK(browser.containers().size() == 1 && browser.containers().front().name == "Own");
    // Gone from there, it is a page of the web's again. (The tab that was
    // opened is in front: a blank page is not one of the browser's own.)
    asks_for("Blank");
    CHECK(browser.containers().size() == 1 && browser.containers().front().name == "Own");
}

// A page whose script never ends does not keep its tab: the reader goes to
// another address, and the script is ended for that. (It would otherwise
// run on: a page on a thread of its own is not cut short for running long.)
void test_a_page_that_never_ends_is_left_at_once()
{
    Pages pages;
    Loop loop;
    ui::Browser browser(pages, ui::Theme {}, 800, 600);
    browser.set_page_threads(loop.waker());
    browser.set_pages_in_engines(true);
    browser.open(url_of("https://spin.test/spin"));
    CHECK(loop.until(browser, [&] { return browser.page_title() == "spinning"; }));
    // Well into its loop by now.
    steady::time_point const settled = steady::now();
    static_cast<void>(loop.until(browser, [&] { return ms_since(settled) > 400; }));
    CHECK_EQ(browser.page_title(), "spinning");
    steady::time_point const from = steady::now();
    browser.open(url_of("https://green.test/green"));
    CHECK(loop.until(browser, [&] { return browser.page_title() == "green"; }, 8000));
    double const took = ms_since(from);
    std::fprintf(stderr, "  leaving a page that never ends took %.0f ms\n", took);
    // Far short of the ten seconds a script was once given before it was cut.
    CHECK(took < 3000);
    // And back to it and away again by the Back button, the same.
    browser.back();
    CHECK(loop.until(browser, [&] { return browser.page_title() == "spinning"; }));
    steady::time_point const again = steady::now();
    static_cast<void>(loop.until(browser, [&] { return ms_since(again) > 400; }));
    steady::time_point const leaving = steady::now();
    browser.forward();
    CHECK(loop.until(browser, [&] { return browser.page_title() == "green"; }, 8000));
    CHECK(ms_since(leaving) < 3000);
}

void test_two_pages_run_at_the_same_time()
{
    Pages pages;
    Loop loop;
    ui::Browser browser(pages, ui::Theme {}, 800, 600);
    browser.set_page_threads(loop.waker());
    browser.set_pages_in_engines(true);
    browser.open(url_of("https://one.test/green"));
    browser.new_tab();
    browser.open(url_of("https://two.test/green"));
    CHECK(loop.until(browser, [&] { return browser.tab_title(0) == "green" && browser.tab_title(1) == "green"; }));
    // Both pages busy from the same moment: done in the time one takes, not two.
    steady::time_point const from = steady::now();
    browser.select_tab(0);
    browser.open(url_of("https://one.test/busy"));
    browser.select_tab(1);
    browser.open(url_of("https://two.test/busy"));
    CHECK(loop.until(browser, [&] { return browser.tab_title(0) == "done" && browser.tab_title(1) == "done"; }));
    double const took = ms_since(from);
    CHECK(took >= busy_ms);
    CHECK(took < 2 * busy_ms);
    // (And the tab that is not shown said what its page is called now.)
    CHECK_EQ(browser.active_tab(), std::size_t { 1 });
}

void test_what_the_reader_does_reaches_the_page()
{
    Pages pages;
    Loop loop;
    ui::Browser browser(pages, ui::Theme {}, 800, 600);
    browser.set_page_threads(loop.waker());
    browser.set_pages_in_engines(true);
    browser.open(url_of("https://click.test/click"));
    CHECK(loop.until(browser, [&] { return browser.page_title() == "waiting"; }));
    Rect const page = browser.chrome_layout().content;
    CHECK(page.height > 300);
    browser.mouse_move(page.x + 50, page.y + 50);
    browser.mouse_down(page.x + 50, page.y + 50, 1);
    browser.mouse_up(page.x + 50, page.y + 50, 1);
    CHECK(loop.until(browser, [&] { return browser.page_title() == "clicked"; }));
    // The page's picture reaches the window's frame: a green page is green
    // where the page is drawn.
    browser.open(url_of("https://green.test/green"));
    CHECK(loop.until(browser, [&] {
        if (browser.page_title() != "green")
            return false;
        Bitmap const& frame = browser.frame();
        Color const at = frame.pixel(page.x + page.width / 2, page.y + page.height - 10);
        return at.r == 0 && at.g == 128 && at.b == 0;
    }));
    // A tab that is closed and asked back comes back where it was.
    browser.new_tab();
    CHECK_EQ(browser.tab_count(), std::size_t { 2 });
    browser.close_tab(0);
    CHECK_EQ(browser.tab_count(), std::size_t { 1 });
    browser.reopen_closed_tab();
    CHECK_EQ(browser.tab_count(), std::size_t { 2 });
    CHECK(loop.until(browser, [&] { return browser.tab_title(0) == "green"; }));
    CHECK_EQ(browser.active_tab(), std::size_t { 0 });
}

// What the window showed of a video while its page played it and then
// kept its own thread: how many different pictures reached the frame
// between the page saying it plays and saying it is done, and the longest
// the frame went without a new one.
struct Shown {
    int pictures = 0;
    double longest_wait_ms = 0;
    double took_ms = 0;
    Color beside; // the page, beside the video
    bool done = false;
    bool scaled_layer = false; // the plan held the video's frame as a layer to scale
    bool decoded_layer = false; // and held it as it was decoded, its colors left to the compositor
};

// Has the page spin, now that whoever asks is watching: a machine that was
// slow to come to that has missed nothing.
void press_to_begin(ui::Browser& browser, Rect const& page)
{
    browser.mouse_down(page.x + 600, page.y + 300, 1);
    browser.mouse_up(page.x + 600, page.y + 300, 1);
}

Shown watch_a_video(bool layers, bool frame_as_layers = false)
{
    Pages pages;
    {
        auto const fixture = std::filesystem::path(__FILE__).parent_path() / "fixtures" / "media" / "vp9-144p.webm";
        std::ifstream in(fixture, std::ios::binary);
        std::vector<std::uint8_t> const stream { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
        pages.video_stream = base64_encode(stream);
    }
    Loop loop;
    ui::Browser browser(pages, ui::Theme {}, 800, 600);
    // A decoder of the test's own: each frame shown is another grey, so
    // that one picture is seen to give way to the next.
    browser.set_video_opener([](std::string const&, std::span<std::uint8_t const>, std::string&) { return std::make_shared<media::VideoPipeline>(std::make_unique<test::TestAccelerator>(true)); });
    browser.set_video_layers(layers);
    // The frame put together from the shell's plan, where the video is a
    // layer the compositor scales into its place.
    browser.set_layered(frame_as_layers);
    browser.set_page_threads(loop.waker());
    browser.set_pages_in_engines(true);
    browser.open(url_of("https://video.test/video"));
    Shown shown;
    if (!loop.until(browser, [&] { return browser.page_title() == "playing"; }))
        return shown;
    Rect const page = browser.chrome_layout().content;
    steady::time_point const from = steady::now();
    steady::time_point last_at = from;
    std::optional<Color> last;
    press_to_begin(browser, page);
    while (ms_since(from) < 10000) {
        if (browser.load_ready())
            browser.tick();
        browser.run_scripts();
        if (browser.page_title() == "done") {
            shown.done = true;
            break;
        }
        if (browser.needs_paint()) {
            Bitmap const& frame = browser.frame();
            Color const at = frame.pixel(page.x + 160, page.y + 90); // the middle of the video
            shown.beside = frame.pixel(page.x + 500, page.y + 90);
            if (!last || !(at == *last)) {
                if (last) {
                    ++shown.pictures;
                    shown.longest_wait_ms = std::max(shown.longest_wait_ms, ms_since(last_at));
                }
                last = at;
                last_at = steady::now();
            }
            if (frame_as_layers) {
                for (gpu::Layer const& layer : browser.frame_plan().layers)
                {
                    shown.scaled_layer = shown.scaled_layer || ((layer.picture || layer.yuv) && !layer.dest.is_empty());
                    shown.decoded_layer = shown.decoded_layer || (layer.yuv && !layer.dest.is_empty());
                }
            }
        }
        std::unique_lock<std::mutex> lock(loop.mutex);
        loop.woken.wait_for(lock, std::chrono::milliseconds(2), [&loop] { return loop.wake; });
        loop.wake = false;
    }
    shown.longest_wait_ms = std::max(shown.longest_wait_ms, ms_since(last_at));
    shown.took_ms = ms_since(from);
    return shown;
}

// A video's pictures do not wait for the page's thread: while the page
// spins for six tenths of a second the window goes on showing a new picture
// every thirtieth — put on the page by the compositor, which is no thread
// of the page's nor the window's. The control is the same page with its
// video left to its own painting: there the pictures stop for as long as
// the page spins, which is what a reader saw as a stutter.
void test_a_video_plays_on_while_its_page_is_busy()
{
    Shown const apart = watch_a_video(true);
    Shown const painted = watch_a_video(false);
    CHECK(apart.done);
    CHECK(apart.took_ms >= video_busy_ms);
    // About twenty pictures come due in the seven tenths of a second. A
    // shared runner that wakes this loop late sees fewer of them (nine,
    // on a loaded one), so the count is held against the control run on
    // the same machine a moment later and not against a good machine: at
    // least twice the pictures of a video its page paints, and no wait
    // half as long as the page was busy.
    CHECK(apart.pictures >= 2 * std::max(painted.pictures, 3));
    CHECK(apart.longest_wait_ms < video_busy_ms / 2);
    // Beside the video the page is its own blue, and no hole shows.
    CHECK((apart.beside == Color::rgb(0, 0, 160)));

    std::cout << "a video while its page is busy: " << apart.pictures << " pictures, the longest wait "
              << apart.longest_wait_ms << " ms; painted by its page: " << painted.pictures << " pictures, "
              << painted.longest_wait_ms << " ms\n";
    CHECK(painted.done);
    CHECK(painted.took_ms >= video_busy_ms);
    CHECK(painted.pictures <= 8);
    CHECK(painted.longest_wait_ms >= video_busy_ms - 50);
    CHECK((painted.beside == Color::rgb(0, 0, 160)));

    // The same in a window that draws layers: the video's frames reach the
    // frame as layers of their own, as many of them and as steadily.
    Shown const as_layers = watch_a_video(true, true);
    std::cout << "the same with the frame as layers: " << as_layers.pictures << " pictures, the longest wait " << as_layers.longest_wait_ms << " ms\n";
    CHECK(as_layers.done);
    CHECK(as_layers.scaled_layer);
    CHECK(as_layers.decoded_layer);
    CHECK(!apart.scaled_layer);
    CHECK(as_layers.pictures >= 2 * std::max(painted.pictures, 3));
    CHECK(as_layers.longest_wait_ms < video_busy_ms / 2);
    CHECK((as_layers.beside == Color::rgb(0, 0, 160)));
}

// What a reader sees of a box an animation slides across the page.
struct Slid {
    int places = 0; // how many times the box was seen somewhere else
    double longest_wait_ms = 0; // the longest it stood still
    double longest_turn_ms = 0; // of the window's own loop, which waits for no page
    double took_ms = 0;
    int widest = 0; // the most of its color seen in its row in any frame
    int narrowest = 1 << 20;
    Color under; // the page under the box's row
    bool done = false;
    ui::Profile profile;
};

Slid watch_a_box_slide(bool frame_as_layers)
{
    Pages pages;
    Loop loop;
    ui::Browser browser(pages, ui::Theme {}, 800, 600);
    browser.set_layered(frame_as_layers);
    browser.set_page_threads(loop.waker());
    browser.set_pages_in_engines(true);
    browser.open(url_of("https://slide.test/slide"));
    Slid slid;
    if (!loop.until(browser, [&] { return browser.page_title() == "moving"; }))
        return slid;
    Rect const page = browser.chrome_layout().content;
    steady::time_point const from = steady::now();
    steady::time_point last_at = from;
    std::optional<int> last;
    press_to_begin(browser, page);
    while (ms_since(from) < 10000) {
        steady::time_point const turn = steady::now();
        if (browser.load_ready())
            browser.tick();
        browser.run_scripts();
        if (browser.page_title() == "done") {
            slid.done = true;
            break;
        }
        if (browser.needs_paint()) {
            Bitmap const& frame = browser.frame();
            // The box's row: where its color begins, and how much of it there is.
            int first = -1;
            int count = 0;
            for (int x = page.x; x < page.right(); ++x) {
                Color const at = frame.pixel(x, page.y + 30);
                if (at.r > 200 && at.g > 150 && at.b < 90) {
                    if (first < 0)
                        first = x;
                    ++count;
                }
            }
            slid.under = frame.pixel(page.x + 700, page.y + 80);
            if (first >= 0) {
                slid.widest = std::max(slid.widest, count);
                slid.narrowest = std::min(slid.narrowest, count);
                if (!last || first != *last) {
                    if (last) {
                        ++slid.places;
                        slid.longest_wait_ms = std::max(slid.longest_wait_ms, ms_since(last_at));
                    }
                    last = first;
                    last_at = steady::now();
                }
            }
        }
        slid.longest_turn_ms = std::max(slid.longest_turn_ms, ms_since(turn));
        std::unique_lock<std::mutex> lock(loop.mutex);
        loop.woken.wait_for(lock, std::chrono::milliseconds(2), [&loop] { return loop.wake; });
        loop.wake = false;
    }
    slid.longest_wait_ms = std::max(slid.longest_wait_ms, ms_since(last_at));
    slid.took_ms = ms_since(from);
    slid.profile = browser.profile();
    return slid;
}

// A box whose transform an animation runs goes on moving while its page is
// busy: in a window that draws layers the box is a layer of its own, which
// the window moves by what the page said of the animation, and the page's
// thread, spinning for six tenths of a second, holds nothing up. The control
// is the same page in a window that draws its frame as one picture: there
// the box stands still for as long as the page spins. The box is seen once
// in every frame, never doubled (painted into the page's bands as well) and
// never missing.
void test_an_animated_box_moves_on_while_its_page_is_busy()
{
    Slid const apart = watch_a_box_slide(true);
    Slid const painted = watch_a_box_slide(false);
    std::cout << "a box sliding while its page is busy, as a layer: " << apart.places << " places, the longest wait " << apart.longest_wait_ms
              << " ms, the longest turn of the window's loop " << apart.longest_turn_ms << " ms, " << apart.narrowest << " to " << apart.widest << " px of it seen; painted by its page: " << painted.places
              << " places, " << painted.longest_wait_ms << " ms; asked " << apart.profile.plane_probes << " times whether it can be apart, its picture painted "
              << apart.profile.plane_paints << " times\n";
    CHECK(apart.done);
    CHECK(apart.took_ms >= video_busy_ms);
    // Some forty frames come due while the page spins; a shared runner that
    // wakes this loop late sees fewer.
    CHECK(apart.places >= 12);
    CHECK(apart.longest_wait_ms < video_busy_ms / 2);
    // Sixty pixels wide, give or take the edge it is drawn between.
    CHECK(apart.narrowest >= 58);
    CHECK(apart.widest <= 62);
    CHECK((apart.under == Color::rgb(0, 90, 0)));
    // Shown apart: asked once or twice whether it can be, painted once.
    CHECK(apart.profile.plane_probes >= 1);
    CHECK(apart.profile.plane_paints >= 1);
    CHECK(apart.profile.plane_paints <= 3);
    CHECK(apart.profile.paints_with_planes >= 1);

    CHECK(painted.done);
    CHECK(painted.took_ms >= video_busy_ms);
    CHECK(painted.longest_wait_ms >= video_busy_ms - 50);
    CHECK_EQ(painted.profile.paints_with_planes, std::uint64_t { 0 });
    CHECK((painted.under == Color::rgb(0, 90, 0)));
}

// What a reader sees of a box that scrolls when the wheel turns over it
// while its page is busy.
struct Scrolled {
    double moved_after_ms = -1; // from the wheel to the box's contents moving in the frame
    double done_after_ms = -1; // from the wheel to the page saying it is done
    Color before; // the contents under the pointer, before the wheel
    Color after; // and once everything has come to rest
    Color beside; // the page beside the box
    Color under; // and below it
    bool done = false;
    int layers_through_the_box = 0; // layers of the plan cut to the box's scrollport
    // Bands of the page around the box painted, and kept as they were, from
    // the wheel to rest.
    std::uint64_t page_bands_painted = 0;
    std::uint64_t page_bands_kept = 0;
};

Scrolled wheel_a_box_while_its_page_is_busy(bool frame_as_layers, char const* page_named = "list")
{
    Pages pages;
    Loop loop;
    ui::Browser browser(pages, ui::Theme {}, 800, 600);
    browser.set_layered(frame_as_layers);
    browser.set_page_threads(loop.waker());
    browser.set_pages_in_engines(true);
    browser.open(url_of(std::string("https://list.test/") + page_named));
    Scrolled scrolled;
    if (!loop.until(browser, [&] { return browser.page_title() == "ready"; }))
        return scrolled;
    Rect const page = browser.chrome_layout().content;
    auto const shown = [&](int x, int y) {
        if (browser.needs_paint())
            static_cast<void>(browser.frame());
        return browser.frame().pixel(page.x + x, page.y + y);
    };
    // The page spins from four tenths of a second after it said ready: the
    // wheel turns half a second after, in the middle of the box.
    steady::time_point const ready = steady::now();
    loop.until(browser, [&] { return ms_since(ready) >= 500; }, 2000);
    scrolled.before = shown(100, 100);
    ui::Profile const at_the_wheel = browser.profile();
    browser.wheel(page.x + 100, page.y + 100, -3);
    steady::time_point const wheeled = steady::now();
    while (ms_since(wheeled) < 10000) {
        if (browser.load_ready())
            browser.tick();
        browser.run_scripts();
        if (scrolled.moved_after_ms < 0 && !(shown(100, 100) == scrolled.before))
            scrolled.moved_after_ms = ms_since(wheeled);
        if (scrolled.done_after_ms < 0 && browser.page_title() == "done") {
            scrolled.done_after_ms = ms_since(wheeled);
            scrolled.done = true;
        }
        // To rest: a while after the page is done.
        if (scrolled.done && ms_since(wheeled) > scrolled.done_after_ms + 400)
            break;
        std::unique_lock<std::mutex> lock(loop.mutex);
        loop.woken.wait_for(lock, std::chrono::milliseconds(2), [&loop] { return loop.wake; });
        loop.wake = false;
    }
    scrolled.after = shown(100, 100);
    scrolled.beside = shown(500, 100);
    scrolled.under = shown(100, 220);
    if (frame_as_layers) {
        Rect const port { page.x, page.y, 300, 200 };
        for (gpu::Layer const& layer : browser.frame_plan().layers)
            scrolled.layers_through_the_box += layer.picture && layer.clip == port;
    }
    scrolled.page_bands_painted = browser.profile().view_band_paints - at_the_wheel.view_band_paints;
    scrolled.page_bands_kept = browser.profile().view_band_reuses - at_the_wheel.view_band_reuses;
    return scrolled;
}

// A box that scrolls goes on scrolling while its page is busy: in a window
// that draws layers what is inside the box is layers of its own, and a wheel
// over it moves them at once, the page hearing of it when its thread is
// free. The control is the same page in a window that draws one picture:
// there the wheel shows nothing until the page has done spinning. Both come
// to rest on the same picture, with nothing of the page around the box
// disturbed.
void test_a_box_scrolls_on_while_its_page_is_busy()
{
    Scrolled const apart = wheel_a_box_while_its_page_is_busy(true);
    Scrolled const painted = wheel_a_box_while_its_page_is_busy(false);
    std::cout << "a wheel over a box that scrolls while its page is busy: moved after " << apart.moved_after_ms << " ms as layers (the page done after "
              << apart.done_after_ms << " ms), after " << painted.moved_after_ms << " ms painted by its page (done after " << painted.done_after_ms
              << " ms); " << apart.layers_through_the_box << " layers through the box\n";
    CHECK(apart.done);
    CHECK(painted.done);
    CHECK(apart.layers_through_the_box >= 2);
    // The wheel turned with some four tenths of a second of spinning left.
    CHECK(apart.done_after_ms >= 250);
    CHECK(apart.moved_after_ms >= 0);
    // (Long before the page is done; how soon is the machine's to say, which
    // may have other work.)
    CHECK(apart.moved_after_ms < apart.done_after_ms / 2);
    CHECK(painted.moved_after_ms >= painted.done_after_ms - 50);
    // The same picture in the end, and another than before the wheel.
    CHECK(!(apart.after == apart.before));
    CHECK((apart.after == painted.after));
    CHECK((apart.before == painted.before));
    CHECK((apart.beside == Color::rgb(0, 0, 160)));
    CHECK((apart.under == Color::rgb(0, 90, 0)));
    CHECK((painted.beside == Color::rgb(0, 0, 160)));
    // The page's own bands, the box in them, are not painted again for the
    // wheel: nothing in them moved.
    CHECK(apart.page_bands_painted == 0);
    CHECK(apart.page_bands_kept >= 1);

    // And a box whose rows are lines of its own, which move with them.
    Scrolled const lines = wheel_a_box_while_its_page_is_busy(true, "lines");
    Scrolled const lines_painted = wheel_a_box_while_its_page_is_busy(false, "lines");
    std::cout << "the same over a box of lines: moved after " << lines.moved_after_ms << " ms as layers, " << lines.layers_through_the_box
              << " layers through the box; bands of the page painted again " << lines.page_bands_painted << ", kept " << lines.page_bands_kept
              << " (a box of blocks: " << apart.page_bands_painted << ", " << apart.page_bands_kept << ")\n";
    CHECK(lines.done);
    CHECK(lines_painted.done);
    CHECK(lines.layers_through_the_box >= 2);
    CHECK(lines.moved_after_ms >= 0);
    CHECK(lines.moved_after_ms < lines.done_after_ms / 2);
    CHECK(!(lines.after == lines.before));
    CHECK((lines.after == lines_painted.after));
    CHECK((lines.before == lines_painted.before));
    CHECK(lines.page_bands_painted == 0);
    CHECK(lines.page_bands_kept >= 1);
}

} // namespace

// A GPU as the window has one: a compositor with a target of its own, and a
// painter on the same device offered to the pages while this lives.
class LayersGpu {
public:
    // Null where the machine has no Vulkan device (a CPU's will do).
    static std::unique_ptr<LayersGpu> open()
    {
#ifdef SASHFOLD_VULKAN
        std::string error;
        gpu::vulkan::DeviceWish wish;
        wish.software_too = true;
        std::unique_ptr<gpu::vulkan::Device> device = gpu::vulkan::Device::open(wish, error);
        std::unique_ptr<gpu::vulkan::Compositor> compositor = device ? gpu::vulkan::Compositor::create(std::move(device), error) : nullptr;
        if (!compositor) {
            char const* const required = std::getenv("SASHFOLD_REQUIRE_GPU");
            CHECK(!(required && std::string_view(required) == "1"));
            std::cout << "no page is drawn on a GPU here: " << error << "\n";
            return nullptr;
        }
        auto made = std::unique_ptr<LayersGpu>(new LayersGpu);
        made->m_compositor = std::move(compositor);
        gpu::raster::set_page_painter(gpu::raster::make_vulkan_page_painter(made->m_compositor->shared_device()));
        return made;
#else
        return nullptr;
#endif
    }
    ~LayersGpu() { gpu::raster::set_page_painter(nullptr); }

    bool show(gpu::FramePlan const& plan, Bitmap& into)
    {
#ifdef SASHFOLD_VULKAN
        if (!m_target)
            m_target = m_compositor->make_target(plan.width, plan.height);
        return m_target && m_compositor->render(plan, *m_target) && m_compositor->read_back(*m_target, into);
#else
        return plan.width == into.width();
#endif
    }
    std::uint64_t drawn_there() const
    {
#ifdef SASHFOLD_VULKAN
        return m_compositor->counts().drawn_there;
#else
        return 0;
#endif
    }

private:
    LayersGpu() = default;
#ifdef SASHFOLD_VULKAN
    std::unique_ptr<gpu::vulkan::Compositor> m_compositor;
    gpu::vulkan::Compositor::Target* m_target = nullptr;
#endif
};

// The frame a window that draws layers shows is the frame one that draws a
// picture shows: the same page scrolled by the same wheel in two shells, one
// of them handing out its frame as layers, until the two frames agree — to
// within the rounding of the bar laid over the page — on a page that has
// moved. The layered shell's plan then holds the page's bands themselves,
// and no picture of the whole view.
//
// With a GPU the page is drawn there too, by its own thread
// (raster::PagePainter), and the frame compared is the one the GPU put
// together of it, read back.
// The page `tangled` has a box over its fixed ones, so none of it can be
// scrolled apart from the rest: drawn on the GPU, it is one picture of the
// view, and the window leaves its scrolling to the page.
// What a reader sees of a canvas its page draws on at every frame.
struct Drawn {
    bool began = false;
    int places = 0; // how many times the canvas's box was seen somewhere else
    int widest = 0; // the most of its color seen in its row in any frame
    int narrowest = 1 << 20;
    bool through = true; // the page was seen through the rest of the canvas, every time
    bool whole_color = true; // the box's own color was seen as it is, every time
    bool edge = true; // the canvas ended where its box does, every time
    bool over = true; // the page's box over the canvas was seen over it, every time
    ui::Profile before;
    ui::Profile after;
};

// `gpu`: the window and its pages draw there, and the frame is read back from it.
Drawn watch_a_canvas(bool frame_as_layers, std::string const& which, LayersGpu* gpu = nullptr)
{
    Pages pages;
    Loop loop;
    ui::Browser browser(pages, ui::Theme {}, 800, 600);
    browser.set_layered(frame_as_layers);
    browser.set_page_threads(loop.waker());
    browser.set_pages_in_engines(true);
    browser.open(url_of("https://canvas.test/" + which));
    Drawn drawn;
    if (!loop.until(browser, [&] { return browser.page_title() == "drawing"; }))
        return drawn;
    drawn.began = true;
    int const scale = which.find("scaled") != std::string::npos ? 2 : 1;
    Rect const page = browser.chrome_layout().content;
    // (A moment for the page to be asked whether its canvas can be apart.)
    loop.until(browser, [] { return false; }, 150);
    drawn.before = browser.profile();
    steady::time_point const from = steady::now();
    std::optional<int> last;
    while (ms_since(from) < 900) {
        if (browser.load_ready())
            browser.tick();
        browser.run_scripts();
        if (browser.needs_paint()) {
            Bitmap const& painted = browser.frame();
            Bitmap composed(1, 1);
            if (gpu != nullptr)
                CHECK(gpu->show(browser.frame_plan(), composed));
            Bitmap const& frame = gpu != nullptr ? composed : painted;
            int first = -1;
            int count = 0;
            for (int x = page.x; x < page.x + 200 * scale; ++x) {
                Color const at = frame.pixel(x, page.y + 60 * scale);
                if (at.r > 200 && at.g > 150 && at.b < 90) {
                    if (first < 0)
                        first = x;
                    ++count;
                }
            }
            if (first >= 0) {
                drawn.widest = std::max(drawn.widest, count);
                drawn.narrowest = std::min(drawn.narrowest, count);
                drawn.whole_color = drawn.whole_color && (frame.pixel(first + 20 * scale, page.y + 60 * scale) == Color::rgb(250, 200, 0));
                if (!last || first != *last) {
                    if (last)
                        ++drawn.places;
                    last = first;
                }
            }
            // Above the box the canvas has nothing, and at its foot it ends.
            drawn.through = drawn.through && (frame.pixel(page.x + 100 * scale, page.y + 5 * scale) == Color::rgb(0, 0, 160));
            drawn.edge = drawn.edge && (frame.pixel(page.x + 100 * scale, page.y + 100 * scale - 1) == Color::rgb(0, 0, 160))
                && (frame.pixel(page.x + 100 * scale, page.y + 100 * scale + 1) == Color::rgb(0, 90, 0))
                && (frame.pixel(page.x + 200 * scale + 1, page.y + 60 * scale) == Color::rgb(0, 0, 160));
            drawn.over = drawn.over && (frame.pixel(page.x + 160, page.y + 60) == Color::rgb(200, 0, 200));
        }
        std::unique_lock<std::mutex> lock(loop.mutex);
        loop.woken.wait_for(lock, std::chrono::milliseconds(2), [&loop] { return loop.wake; });
        loop.wake = false;
    }
    drawn.after = browser.profile();
    return drawn;
}

// What a page lays over itself — the list of a select — is seen, however
// the page is shown: as one picture, or in its parts, where nothing of the
// page is put together by the page.
void test_a_pages_own_list_is_seen(LayersGpu* gpu, bool frame_as_layers)
{
    Pages pages;
    Loop loop;
    ui::Browser browser(pages, ui::Theme {}, 800, 600);
    browser.set_layered(frame_as_layers);
    browser.set_page_threads(loop.waker());
    browser.set_pages_in_engines(true);
    browser.open(url_of("https://choose.test/choose"));
    CHECK(loop.until(browser, [&] { return browser.page_title() == "choose"; }));
    Rect const page = browser.chrome_layout().content;
    Bitmap composed(1, 1);
    auto const seen = [&](int x, int y) {
        Bitmap const& painted = browser.frame();
        if (gpu != nullptr)
            CHECK(gpu->show(browser.frame_plan(), composed));
        return (gpu != nullptr ? composed : painted).pixel(x, y);
    };
    loop.until(browser, [] { return false; }, 200);
    CHECK((seen(page.x + 40, page.y + 80) == Color::rgb(0, 0, 160)));
    browser.mouse_move(page.x + 30, page.y + 12);
    browser.mouse_down(page.x + 30, page.y + 12, 1);
    browser.mouse_up(page.x + 30, page.y + 12, 1);
    bool const shown = loop.until(browser, [&] { return !(seen(page.x + 40, page.y + 80) == Color::rgb(0, 0, 160)); }, 3000);
    std::cout << "a select's list on a page shown " << (frame_as_layers ? (gpu != nullptr ? "in parts drawn on the GPU" : "in parts") : "as one picture") << ": "
              << (shown ? "seen" : "NOT seen") << "\n";
    CHECK(shown);
}

// A canvas is laid over its page by the window, where the window draws
// layers and nothing of the page is painted over the canvas: what its page
// draws on it at every frame is handed over as it is, and the page's bands
// are not painted again for it. The controls: the same page in a window that
// draws its frame as one picture, where the page paints the canvas itself;
// and a page with a box of its own over the canvas, whose canvas the page
// must paint, under that box.
void test_a_canvas_is_laid_over_its_page(LayersGpu* gpu)
{
    for (std::string const which : { "canvas", "canvas-scaled" }) {
        int const scale = which == "canvas" ? 1 : 2;
        Drawn const apart = watch_a_canvas(true, which, gpu);
        std::uint64_t const bands = apart.after.view_band_paints - apart.before.view_band_paints;
        std::uint64_t const with_planes = apart.after.paints_with_planes - apart.before.paints_with_planes;
        std::uint64_t const handed = apart.after.canvas_frames_apart - apart.before.canvas_frames_apart;
        std::cout << (gpu != nullptr ? "drawn on the GPU, " : "") << which << " as a layer: seen in " << apart.places << " places, " << apart.narrowest << " to " << apart.widest
                  << " px of its box; the view's bands painted " << bands << " times, " << with_planes << " paintings with it apart, " << handed
                  << " drawings handed over alone\n";
        CHECK(apart.began);
        CHECK(apart.places >= 10);
        CHECK(apart.narrowest >= 40 * scale - 2);
        CHECK(apart.widest <= 40 * scale + 2);
        CHECK(apart.whole_color);
        CHECK(apart.through);
        CHECK(apart.edge);
        CHECK(with_planes + handed >= 10);
        CHECK(bands <= 2);
        // Where the page is drawn in parts on the GPU, a new drawing is
        // handed over with nothing painted at all.
        if (gpu != nullptr) {
            CHECK(handed >= 10);
            CHECK(with_planes <= 3);
        }

        Drawn const painted = watch_a_canvas(false, which);
        CHECK(painted.began);
        CHECK(painted.places >= 10);
        CHECK(painted.narrowest >= 40 * scale - 2);
        CHECK(painted.widest <= 40 * scale + 2);
        CHECK(painted.through);
        CHECK(painted.edge);
        CHECK_EQ(painted.after.paints_with_planes - painted.before.paints_with_planes, std::uint64_t { 0 });
        CHECK_EQ(painted.after.canvas_frames_apart - painted.before.canvas_frames_apart, std::uint64_t { 0 });
    }
    Drawn const under = watch_a_canvas(true, "canvas-over", gpu);
    std::cout << "a canvas under a box of its page: seen in " << under.places << " places\n";
    CHECK(under.began);
    CHECK(under.places >= 10);
    CHECK(under.over);
    CHECK(under.through);
    CHECK_EQ(under.after.paints_with_planes - under.before.paints_with_planes, std::uint64_t { 0 });
    CHECK_EQ(under.after.canvas_frames_apart - under.before.canvas_frames_apart, std::uint64_t { 0 });
    // (The control for `over`: without the box, the page shows there.)
    Drawn const bare = watch_a_canvas(true, "canvas", gpu);
    CHECK(!bare.over);
}

void test_layers_show_what_the_frame_shows(LayersGpu* gpu, bool tangled = false)
{
    Pages pages;
    Loop loop;
    Loop other_loop;
    ui::Browser flat(pages, ui::Theme {}, 800, 600);
    flat.set_page_threads(other_loop.waker());
    flat.set_pages_in_engines(true);
    ui::Browser layered(pages, ui::Theme {}, 800, 600);
    layered.set_layered(true);
    layered.set_page_threads(loop.waker());
    layered.set_pages_in_engines(true);
    CHECK(layered.layered());
    std::string const address = tangled ? "https://tall.test/tall-tangled" : "https://tall.test/tall";
    flat.open(url_of(address));
    layered.open(url_of(address));
    auto const turn = [](ui::Browser& browser) {
        if (browser.load_ready())
            browser.tick();
        browser.run_scripts();
    };
    auto const apart = [](Bitmap const& a, Bitmap const& b) {
        if (a.width() != b.width() || a.height() != b.height())
            return 256;
        int greatest = 0;
        for (std::size_t i = 0; i < a.pixels().size(); ++i)
            greatest = std::max(greatest, std::abs(static_cast<int>(a.pixels()[i]) - static_cast<int>(b.pixels()[i])));
        return greatest;
    };
    Rect const page = layered.chrome_layout().content;
    // The layered shell's frame, put together here from the one plan that
    // is then looked at: the frame and the plan are the same moment's.
    Bitmap composed(1, 1);
    auto const show = [&](gpu::FramePlan const& plan) {
        if (gpu == nullptr)
            gpu::compose(plan, composed);
        else
            CHECK(gpu->show(plan, composed));
    };
    auto const agree = [&] {
        turn(flat);
        if (flat.page_title() != "tall" || layered.page_title() != "tall")
            return false;
        show(layered.frame_plan());
        return apart(flat.frame(), composed) <= 3;
    };
    CHECK(loop.until(layered, agree));
    Color const before = flat.frame().pixel(page.x + 200, page.y + 300);
    for (int notch = 0; notch < 6; ++notch) {
        flat.wheel(page.x + 200, page.y + 300, -3);
        layered.wheel(page.x + 200, page.y + 300, -3);
    }
    // Both frames are let come to rest — a wheel's glide and the page's
    // catching up are over when neither has changed for a while — and then
    // compared once: two pages still moving can agree by chance.
    Bitmap flat_shown(1, 1);
    Bitmap layers_shown(1, 1);
    steady::time_point changed = steady::now();
    bool const at_rest = loop.until(layered, [&] {
        turn(flat);
        Bitmap const& shown = flat.frame();
        show(layered.frame_plan());
        bool const scrolled = !(shown.pixel(page.x + 200, page.y + 300) == before);
        if (!scrolled || shown.pixels() != flat_shown.pixels() || composed.pixels() != layers_shown.pixels()) {
            flat_shown = shown;
            layers_shown = composed;
            changed = steady::now();
            return false;
        }
        return ms_since(changed) > 400;
    });
    CHECK(at_rest);
    int const last_apart = apart(flat_shown, layers_shown);
    CHECK(last_apart <= 3);
    // At rest the plan is the page's bands, and no picture of the whole view.
    int bands = 0;
    int views = 0;
    for (gpu::Layer const& layer : layered.frame_plan().layers) {
        if (layer.clip != page || layer.blend || (!layer.picture && !layer.drawn))
            continue;
        // (Drawn on the GPU, not one of them is the processor's.)
        CHECK_EQ(layer.drawn != nullptr, gpu != nullptr);
        if ((layer.drawn ? layer.drawn->width() : layer.picture->width()) != page.width)
            continue;
        if ((layer.drawn ? layer.drawn->height() : layer.picture->height()) == page.height)
            ++views;
        else
            ++bands;
    }
    CHECK(tangled ? bands == 0 : bands >= 2);
    CHECK_EQ(views, tangled ? 1 : 0);
    std::cout << (gpu ? "drawn on the GPU, " : "") << (tangled ? "tangled, " : "") << "a scrolled page as layers: " << bands << " bands in the plan, the frame " << last_apart << " from the picture's\n";

    // A selection is painted over the page, into a layer of its own that
    // lies over the bands: everything selected, the two frames agree again
    // at rest, the frame is another than before, and the plan has one more
    // layer laid over the page.
    auto const laid_over = [&] {
        int count = 0;
        for (gpu::Layer const& layer : layered.frame_plan().layers)
            count += layer.picture && layer.clip == page && layer.blend;
        return count;
    };
    int const over_before = laid_over();
    Bitmap const unselected = flat_shown;
    flat.key_down(chord(U'A'));
    layered.key_down(chord(U'A'));
    changed = steady::now();
    bool const selected_at_rest = loop.until(layered, [&] {
        turn(flat);
        Bitmap const& shown = flat.frame();
        show(layered.frame_plan());
        if (shown.pixels() == unselected.pixels() || shown.pixels() != flat_shown.pixels() || composed.pixels() != layers_shown.pixels()) {
            flat_shown = shown;
            layers_shown = composed;
            changed = steady::now();
            return false;
        }
        return ms_since(changed) > 400;
    });
    CHECK(selected_at_rest);
    int const selected_apart = apart(flat_shown, layers_shown);
    CHECK(selected_apart <= 3);
    CHECK_EQ(laid_over(), over_before + 1);
    std::cout << "the same with everything selected: the frame " << selected_apart << " from the picture's\n";
    if (gpu != nullptr) {
        // What the processor has of the same bands is the same page.
        gpu::compose(layered.frame_plan(), composed);
        CHECK(apart(flat_shown, composed) <= 3);
        CHECK(gpu->drawn_there() > 0);
    }
}

int main()
{
    test_a_whole_shell_is_held_by_a_busy_page();
    test_the_shell_is_not_held_by_a_busy_page();
    test_a_page_of_the_web_may_not_ask_everything();
    test_a_page_that_never_ends_is_left_at_once();
    test_two_pages_run_at_the_same_time();
    test_what_the_reader_does_reaches_the_page();
    test_a_video_plays_on_while_its_page_is_busy();
    test_an_animated_box_moves_on_while_its_page_is_busy();
    test_a_box_scrolls_on_while_its_page_is_busy();
    test_layers_show_what_the_frame_shows(nullptr);
    test_a_canvas_is_laid_over_its_page(nullptr);
    test_a_pages_own_list_is_seen(nullptr, false);
    test_a_pages_own_list_is_seen(nullptr, true);
    if (std::unique_ptr<LayersGpu> const gpu = LayersGpu::open())
    {
        test_a_canvas_is_laid_over_its_page(gpu.get());
        test_a_pages_own_list_is_seen(gpu.get(), true);
        test_layers_show_what_the_frame_shows(gpu.get());
        test_layers_show_what_the_frame_shows(gpu.get(), true);
    }
    return sashfold::test::report("page_threads");
}
