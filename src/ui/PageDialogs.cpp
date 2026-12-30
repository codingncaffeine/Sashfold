#include "ui/PageDialogs.h"

#include <algorithm>
#include <chrono>
#include <utility>

namespace sashfold::ui {

void PageDialogs::set_wake(std::function<void()> wake)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    m_wake = std::move(wake);
}

PageDialogAnswer PageDialogs::ask(void const* owner, PageDialog dialog, std::function<bool()> const& ended, std::int64_t tab)
{
    std::function<void()> wake;
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        id = m_next++;
        m_asked = described(dialog);
        m_open.push_back(Question { id, owner, tab, std::move(dialog), std::nullopt });
        ++m_generation;
        wake = m_wake;
    }
    if (wake)
        wake();
    PageDialogAnswer given;
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        auto const mine = [&] { return std::ranges::find(m_open, id, &Question::id); };
        // (Looked at now and then: what ends a page tells its thread, which
        // is waiting here, and not this.)
        while (!mine()->answer && !(ended && ended()))
            m_answered.wait_for(lock, std::chrono::milliseconds(20));
        auto const question = mine();
        if (question->answer)
            given = std::move(*question->answer);
        m_open.erase(question);
        ++m_generation;
    }
    if (wake)
        wake();
    return given;
}

std::optional<PageDialogAnswer> PageDialogs::planned(PageDialog const& dialog)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (m_planned.empty())
        return std::nullopt;
    PageDialogAnswer answer = std::move(m_planned.front());
    m_planned.pop_front();
    m_asked = described(dialog);
    return answer;
}

void PageDialogs::plan(PageDialogAnswer answer)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    m_planned.push_back(std::move(answer));
}

void PageDialogs::note(PageDialog const& dialog)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    m_asked = described(dialog);
}

std::optional<PageDialogs::Open> PageDialogs::open_for(void const* owner, std::int64_t tab) const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    for (Question const& question : m_open) {
        if (!question.answer && ((owner && question.owner == owner) || (tab >= 0 && question.tab == tab)))
            return Open { question.id, question.dialog };
    }
    return std::nullopt;
}

void PageDialogs::answer(std::uint64_t id, PageDialogAnswer answer)
{
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        auto const question = std::ranges::find(m_open, id, &Question::id);
        if (question == m_open.end() || question->answer)
            return;
        question->answer = std::move(answer);
        ++m_generation;
    }
    m_answered.notify_all();
}

std::uint64_t PageDialogs::generation() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_generation;
}

std::string PageDialogs::take_asked()
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return std::exchange(m_asked, {});
}

std::string PageDialogs::described(PageDialog const& dialog)
{
    char const* const kind = dialog.kind == PageDialog::Kind::Alert ? "alert"
        : dialog.kind == PageDialog::Kind::Confirm                  ? "confirm"
        : dialog.kind == PageDialog::Kind::Prompt                   ? "prompt"
        : dialog.kind == PageDialog::Kind::Leave                    ? "leave"
        : dialog.kind == PageDialog::Kind::SignIn                   ? "sign-in"
                                                                    : "reload";
    std::string said = std::string(kind) + " " + (dialog.site.empty() ? "page" : dialog.site);
    if (!dialog.message.empty())
        said += " | " + dialog.message;
    if (!dialog.text.empty())
        said += " | " + dialog.text;
    // One line, whatever the page wrote.
    for (std::size_t at = 0; (at = said.find('\n', at)) != std::string::npos; at += 2)
        said.replace(at, 1, "\\n");
    return said;
}

}
