// What the system's assistive tools have of a page that runs in a process of
// its own: a tool that comes when the page is open already finds it, hears
// what changes, asks where its text is, and presses its button; and what it
// has is gone with the page.
#include "Test.h"

#include "a11y/Asked.h"
#include "a11y/Tree.h"
#include "net/Url.h"
#include "platform/Accessibility.h"
#include "platform/linux/PageProcess.h"
#include "text/FontManager.h"
#include "ui/Browser.h"
#include "ui/Theme.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <unistd.h>

using namespace sashfold;

namespace {

struct Pages final : ui::Loader {
    net::FetchResult load(net::Url const& url, std::string const&, bool, std::string_view) override
    {
        std::string const html = url.serialize_path().find("other") != std::string::npos
            ? "<title>Other</title><p>elsewhere</p>"
            : "<title>First</title><h1>Some words</h1><button onclick=\"document.querySelector('p').textContent = 'pressed'; document.title = 'Pressed'\">Press me</button><p>waiting</p>";
        net::FetchResponse response;
        response.status = 200;
        response.headers.push_back({ "Content-Type", "text/html" });
        response.body.assign(html.begin(), html.end());
        response.final_url = url;
        return { std::move(response), "" };
    }
};

// The bridge to a tool, which is there when it is said to be.
class Tool final : public platform::Accessibility {
public:
    std::atomic<bool> there { false };
    bool wanted() const override { return there; }
    void add_document(std::shared_ptr<platform::AccessibleDocument> document) override
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        m_documents.push_back(std::move(document));
    }
    void remove_document(std::shared_ptr<platform::AccessibleDocument> const& document) override
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        std::erase(m_documents, document);
    }
    void set_window(platform::WindowState) override { }
    std::vector<platform::WindowAction> take_window_actions() override { return {}; }
    void wake() override { }
    void wake_window() override { }

    std::vector<std::shared_ptr<platform::AccessibleDocument>> documents()
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        return m_documents;
    }
    // The node of that name or text (a button before the text in it), and the
    // document it is in.
    std::pair<std::shared_ptr<platform::AccessibleDocument>, a11y::NodeData const*> find(std::string_view name)
    {
        for (std::shared_ptr<platform::AccessibleDocument> const& document : documents()) {
            std::shared_ptr<a11y::Snapshot const> const all = document->bridge->snapshot();
            if (!all)
                continue;
            a11y::NodeData const* found = nullptr;
            for (auto const& [id, node] : all->nodes) {
                if ((node->name == name || node->text == name) && (!found || node->role == a11y::Role::Button))
                    found = node.get();
            }
            if (found) {
                m_held.push_back(all);
                return { document, found };
            }
        }
        return {};
    }

private:
    std::mutex m_mutex;
    std::vector<std::shared_ptr<platform::AccessibleDocument>> m_documents;
    std::vector<std::shared_ptr<a11y::Snapshot const>> m_held;
};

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
    bool until(ui::Browser& browser, std::function<bool()> const& so)
    {
        auto const end = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        for (;;) {
            if (browser.load_ready())
                browser.tick();
            browser.run_scripts();
            if (so())
                return true;
            if (std::chrono::steady_clock::now() > end)
                return false;
            std::unique_lock<std::mutex> lock(mutex);
            woken.wait_for(lock, std::chrono::milliseconds(5), [this] { return wake; });
            wake = false;
        }
    }
};

void a_tool_that_comes_later_finds_the_page()
{
    Tool tool;
    platform::set_accessibility(&tool);
    {
        Pages pages;
        Loop loop;
        ui::Browser browser(pages, ui::Theme {}, 800, 600);
        browser.set_page_threads(loop.waker());
        browser.set_pages_in_engines(true);
        browser.open(*net::parse_url("https://site.test/"));
        CHECK(loop.until(browser, [&] { return browser.page_title() == "First"; }));
        CHECK(tool.documents().empty()); // nobody is there

        tool.there = true;
        CHECK(loop.until(browser, [&] { return tool.find("Press me").second != nullptr; }));
        auto const [document, button] = tool.find("Press me");
        if (!button)
            return platform::set_accessibility(nullptr);
        CHECK(button->role == a11y::Role::Button && button->dom == nullptr); // (and nothing of it is here)
        CHECK(loop.until(browser, [&, its = document] { return its->view().shown && !its->view().loading; }));
        CHECK_EQ(document->view().title, std::string("First"));
        CHECK_EQ(document->view().url, std::string("https://site.test/"));

        // Where its words are, which only the page knows.
        a11y::NodeData const* const words = tool.find("Some words").second;
        std::atomic<bool> answered { false };
        std::vector<a11y::Reply::Box> boxes;
        a11y::Question where { .kind = a11y::Question::Kind::Lines };
        for (auto const& [id, node] : document->bridge->snapshot()->nodes) {
            if (node->text == "Some words")
                where.runs.push_back({ id });
        }
        CHECK(words && !where.runs.empty());
        CHECK(document->bridge->ask(where, [&](a11y::Reply reply) {
            boxes = std::move(reply.boxes);
            answered = true;
        }));
        CHECK(loop.until(browser, [&] { return answered.load(); }));
        CHECK(!boxes.empty() && boxes[0].width > 20 && boxes[0].height > 5);

        // It presses the button, and hears what came of it.
        document->bridge->take_events();
        CHECK(std::find(button->actions.begin(), button->actions.end(), "press") != button->actions.end());
        CHECK(document->bridge->ask({ .kind = a11y::Question::Kind::Act, .node = button->id, .text = "press" }, {}));
        CHECK(loop.until(browser, [&] { return tool.find("pressed").second != nullptr; }));
        CHECK(!document->bridge->take_events().empty());
        CHECK(loop.until(browser, [&, its = document] { return its->view().title == "Pressed"; }));

        // Another page, and the first is gone.
        browser.open(*net::parse_url("https://site.test/other"));
        CHECK(loop.until(browser, [&] { return tool.find("elsewhere").second != nullptr && !tool.find("Press me").second; }));
        CHECK_EQ(tool.documents().size(), std::size_t { 1 });

        // The tool goes: nothing is kept up for it. It comes again.
        tool.there = false;
        CHECK(loop.until(browser, [&] { return tool.documents().empty(); }));
        tool.there = true;
        CHECK(loop.until(browser, [&] { return tool.find("elsewhere").second != nullptr; }));
    }
    CHECK(tool.documents().empty()); // with the browser
    platform::set_accessibility(nullptr);
}

// Only the thread that makes a copy of a process is in the copy: another's
// locks would be held there for good. It is made ready first, which is over
// when it has answered for a page.
void the_pages_come_from_a_process_with_one_thread()
{
    std::unique_ptr<platform::PageProcess> const page = platform::start_page_process();
    CHECK(page != nullptr);
    if (!page)
        return;
    auto const told = [](std::string const& of, std::string const& name) {
        std::ifstream file("/proc/" + of + "/status");
        for (std::string line; std::getline(file, line);) {
            if (line.starts_with(name + ":"))
                return std::stoi(line.substr(name.size() + 1));
        }
        return -1;
    };
    int const from = told(std::to_string(page->number()), "PPid");
    CHECK(from > 1 && from != static_cast<int>(::getpid()));
    CHECK_EQ(told(std::to_string(from), "Threads"), 1);
}

}

int main()
{
    setenv("SASHFOLD_PAGE_PROCESS", "1", 1);
    if (!ui::Browser::split_off_pages({})) {
        std::cerr << "no process for the web's pages on this system\n";
        return 1;
    }
    the_pages_come_from_a_process_with_one_thread();
    text::FontManager::instance().set_system_fonts(false);
    a_tool_that_comes_later_finds_the_page();
    return test::report("test_page_tree");
}
