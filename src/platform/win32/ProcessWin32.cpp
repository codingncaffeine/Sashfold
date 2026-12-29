#include "platform/Process.h"

#include <algorithm>
#include <atomic>
#include <string>

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace sashfold::platform {

namespace {

std::wstring wide(std::string const& text)
{
    if (text.empty())
        return {};
    int const size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

// One argument as the command line has to spell it for the program to
// read it back whole (the rules CommandLineToArgvW reads by).
void append_quoted(std::wstring& line, std::wstring const& word)
{
    if (!line.empty())
        line += L' ';
    if (!word.empty() && word.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        line += word;
        return;
    }
    line += L'"';
    std::size_t slashes = 0;
    for (wchar_t const c : word) {
        if (c == L'\\') {
            ++slashes;
            continue;
        }
        if (c == L'"')
            line.append(slashes * 2 + 1, L'\\');
        else
            line.append(slashes, L'\\');
        slashes = 0;
        line += c;
    }
    line.append(slashes * 2, L'\\');
    line += L'"';
}

class WindowsChild final : public ChildProcess {
public:
    WindowsChild(HANDLE process, HANDLE to_child, HANDLE from_child)
        : m_process(process)
        , m_to(to_child)
        , m_from(from_child)
    {
    }
    ~WindowsChild() override
    {
        end();
        close_input();
        CloseHandle(m_from);
        WaitForSingleObject(m_process, 2000);
        CloseHandle(m_process);
    }

    bool write(std::span<std::uint8_t const> bytes) override
    {
        HANDLE const to = m_to.load();
        if (to == nullptr)
            return false;
        std::size_t sent = 0;
        while (sent < bytes.size()) {
            DWORD wrote = 0;
            DWORD const want = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - sent, 1u << 20));
            if (!WriteFile(to, bytes.data() + sent, want, &wrote, nullptr) || wrote == 0)
                return false;
            sent += wrote;
        }
        return true;
    }

    bool read(std::span<std::uint8_t> into) override
    {
        std::size_t had = 0;
        while (had < into.size()) {
            DWORD got = 0;
            DWORD const want = static_cast<DWORD>(std::min<std::size_t>(into.size() - had, 1u << 20));
            if (!ReadFile(m_from, into.data() + had, want, &got, nullptr) || got == 0)
                return false;
            had += got;
        }
        return true;
    }

    void close_input() override
    {
        HANDLE const to = m_to.exchange(nullptr);
        if (to != nullptr)
            CloseHandle(to);
    }

    void end() override
    {
        if (!m_ended.exchange(true))
            TerminateProcess(m_process, 1);
    }

private:
    HANDLE m_process;
    std::atomic<HANDLE> m_to;
    HANDLE m_from;
    std::atomic<bool> m_ended { false };
};

}

std::unique_ptr<ChildProcess> ChildProcess::start(std::string const& program, std::vector<std::string> const& arguments)
{
    SECURITY_ATTRIBUTES inherited {};
    inherited.nLength = sizeof inherited;
    inherited.bInheritHandle = TRUE;
    HANDLE child_in = nullptr, to_child = nullptr, from_child = nullptr, child_out = nullptr;
    if (!CreatePipe(&child_in, &to_child, &inherited, 0))
        return nullptr;
    if (!CreatePipe(&from_child, &child_out, &inherited, 0)) {
        CloseHandle(child_in);
        CloseHandle(to_child);
        return nullptr;
    }
    // Only the program's own ends are its to inherit.
    SetHandleInformation(to_child, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(from_child, HANDLE_FLAG_INHERIT, 0);
    HANDLE const nowhere = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &inherited, OPEN_EXISTING, 0, nullptr);

    std::wstring line;
    append_quoted(line, wide(program));
    for (std::string const& argument : arguments)
        append_quoted(line, wide(argument));
    STARTUPINFOW startup {};
    startup.cb = sizeof startup;
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = child_in;
    startup.hStdOutput = child_out;
    startup.hStdError = nowhere != INVALID_HANDLE_VALUE ? nowhere : nullptr;
    PROCESS_INFORMATION started {};
    BOOL const ok = CreateProcessW(wide(program).c_str(), line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &started);
    CloseHandle(child_in);
    CloseHandle(child_out);
    if (nowhere != INVALID_HANDLE_VALUE)
        CloseHandle(nowhere);
    if (!ok) {
        CloseHandle(to_child);
        CloseHandle(from_child);
        return nullptr;
    }
    CloseHandle(started.hThread);
    return std::make_unique<WindowsChild>(started.hProcess, to_child, from_child);
}

}
