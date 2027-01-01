#include "Test.h"

#include "platform/Confine.h"

#include <string>

#if defined(__linux__)
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <sched.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#endif

#if defined(_WIN32)
#include <cstdio>
#include <thread>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

using namespace sashfold;

#if defined(_WIN32)
namespace {

// The command interpreter started to exit with 42: its exit code, or -1
// when no process could be started.
int run_cmd_exit_42(DWORD flags = 0)
{
    wchar_t interpreter[MAX_PATH];
    if (GetEnvironmentVariableW(L"ComSpec", interpreter, MAX_PATH) == 0)
        return -2;
    wchar_t command[] = L"cmd.exe /c exit 42";
    STARTUPINFOW startup {};
    startup.cb = sizeof startup;
    PROCESS_INFORMATION started {};
    if (!CreateProcessW(interpreter, command, nullptr, nullptr, FALSE, flags, nullptr, nullptr, &startup, &started))
        return -1;
    CloseHandle(started.hThread);
    WaitForSingleObject(started.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(started.hProcess, &code);
    CloseHandle(started.hProcess);
    return static_cast<int>(code);
}

}
#endif

#if defined(__linux__)
namespace {

bool can_make(std::string const& path)
{
    int const fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0)
        return false;
    bool const wrote = write(fd, "x", 1) == 1;
    close(fd);
    return wrote;
}

// Everything beside the places is read, and nothing in them, however it is
// come by. The exit code says which expectation failed; 0 is none.
int secrets_are_kept(std::string const& home)
{
    auto const reads = [](std::string const& path) {
        int const fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd >= 0)
            close(fd);
        return fd >= 0;
    };
    if (!reads(home + "/keys/id") || !reads(home + "/settings/other/token"))
        return 20; // the control
    std::string why;
    if (!platform::keep_from_reading({ home + "/keys", home + "/settings/other", home + "/not/there" }, { home + "/settings/other/mine" }, &why))
        return 21;
    if (reads(home + "/keys/id") || reads(home + "/keys/deep/er/id") || reads(home + "/settings/other/token"))
        return 22;
    if (reads(home + "/link-to-keys/id") || reads(home + "/link-to-a-key") || reads("/proc/self/root" + home + "/keys/id"))
        return 23;
    if (!reads(home + "/note") || !reads(home + "/documents/note") || !reads(home + "/settings/one/file") || !reads(home + "/settings/other/mine/file"))
        return 24;
    if (!reads("/proc/self/status") || !reads("/dev/null"))
        return 25;
    // A later thread, a later file in a folder that was there, a rename from
    // one folder to another.
    bool later = true;
    std::thread([&] { later = reads(home + "/keys/id"); }).join();
    if (later)
        return 26;
    int const made = open((home + "/documents/new").c_str(), O_WRONLY | O_CREAT, 0600);
    if (made < 0 || !reads(home + "/documents/new"))
        return 27;
    close(made);
    if (rename((home + "/documents/new").c_str(), (home + "/settings/one/new").c_str()) != 0)
        return 28;
    // A secret is not brought out by moving it.
    if (rename((home + "/keys/id").c_str(), (home + "/documents/id").c_str()) == 0 && reads(home + "/documents/id"))
        return 29;
    return 0;
}

bool refused(bool call_failed)
{
    return call_failed && errno == EACCES;
}

bool refused_to_make(std::string const& path)
{
    errno = 0;
    return refused(open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600) < 0);
}

// The writes kept to named folders: `inside` is one, `outside` is not, and
// each holds a file `old` made before. The exit code says which
// expectation failed; 0 is none.
int writes_are_kept(std::string const& inside, std::string const& outside, bool with_an_earlier_thread)
{
    int const held = open((outside + "/held").c_str(), O_WRONLY | O_CREAT, 0600);
    if (held < 0)
        return 30;
    int started[2];
    int verdict[2];
    if (pipe(started) != 0 || pipe(verdict) != 0)
        return 31;
    std::thread earlier;
    if (with_an_earlier_thread) {
        earlier = std::thread([&] {
            char go = 0;
            if (read(started[0], &go, 1) != 1)
                _exit(32);
            char const answer = refused_to_make(outside + "/from-the-earlier-thread") && can_make(inside + "/from-the-earlier-thread") ? 'y' : 'n';
            if (write(verdict[1], &answer, 1) != 1)
                _exit(33);
        });
    }
    std::string why;
    bool const kept = platform::keep_writes_to({ inside }, &why);
    if (with_an_earlier_thread) {
        // A kernel that cannot reach a thread already running must say so
        // and give nothing up, never cover one thread and not the other.
        if (!kept) {
            bool const still_free = can_make(outside + "/not-kept");
            if (write(started[1], "g", 1) != 1)
                return 34;
            earlier.join();
            return !why.empty() && still_free ? 0 : 35;
        }
        if (write(started[1], "g", 1) != 1)
            return 36;
        char answer = 0;
        if (read(verdict[0], &answer, 1) != 1 || answer != 'y')
            return 37;
        earlier.join();
    } else if (!kept) {
        return 38;
    }

    // Inside, everything a profile does: a file made, written whole beside
    // itself and renamed over, cut short, removed; a folder made and removed.
    if (!can_make(inside + "/new") || !can_make(inside + "/new.tmp"))
        return 40;
    if (rename((inside + "/new.tmp").c_str(), (inside + "/new").c_str()) != 0)
        return 41;
    if (truncate((inside + "/new").c_str(), 0) != 0 || unlink((inside + "/new").c_str()) != 0)
        return 42;
    if (mkdir((inside + "/folder").c_str(), 0700) != 0 || !can_make(inside + "/folder/deep")
        || rename((inside + "/folder/deep").c_str(), (inside + "/moved").c_str()) != 0 || rmdir((inside + "/folder").c_str()) != 0)
        return 43;

    // Outside, nothing changes: no file made, opened for writing, cut
    // short, removed or renamed; no folder made or removed; nothing moved
    // out, nothing moved in.
    if (!refused_to_make(outside + "/new"))
        return 50;
    errno = 0;
    if (!refused(open((outside + "/old").c_str(), O_WRONLY) < 0))
        return 51;
    errno = 0;
    if (!refused(open((outside + "/old").c_str(), O_RDWR) < 0))
        return 52;
    errno = 0;
    if (!refused(truncate((outside + "/old").c_str(), 0) != 0))
        return 53;
    errno = 0;
    if (!refused(unlink((outside + "/old").c_str()) != 0))
        return 54;
    errno = 0;
    if (!refused(rename((outside + "/old").c_str(), (outside + "/renamed").c_str()) != 0))
        return 55;
    errno = 0;
    if (!refused(mkdir((outside + "/folder").c_str(), 0700) != 0))
        return 56;
    errno = 0;
    if (!refused(rmdir((outside + "/empty").c_str()) != 0))
        return 57;
    errno = 0;
    if (!refused(symlink("/etc/passwd", (outside + "/link").c_str()) != 0))
        return 58;
    // Across the line the kernel answers "another file system" or "no
    // right", by its version; either way nothing moves.
    if (rename((inside + "/moved").c_str(), (outside + "/moved").c_str()) == 0)
        return 59;
    if (rename((outside + "/old").c_str(), (inside + "/taken").c_str()) == 0)
        return 60;
    if (link((outside + "/old").c_str(), (inside + "/linked").c_str()) == 0)
        return 61;

    // Reading is what it was.
    char byte = 0;
    int const reading = open((outside + "/old").c_str(), O_RDONLY);
    if (reading < 0 || read(reading, &byte, 1) != 1 || byte != 'x')
        return 62;
    close(reading);
    // What was open before goes on being written.
    if (write(held, "x", 1) != 1)
        return 63;
    // The device that swallows what it is given, a pipe, a thread.
    int const nothing = open("/dev/null", O_WRONLY);
    if (nothing < 0 || write(nothing, "x", 1) != 1)
        return 64;
    close(nothing);
    bool ran = false;
    std::thread later([&] { ran = refused_to_make(outside + "/from-a-later-thread"); });
    later.join();
    if (!ran)
        return 65;
    // A child made now is kept to the same folders.
    pid_t const grandchild = fork();
    if (grandchild == 0)
        _exit(refused_to_make(outside + "/from-a-child") && can_make(inside + "/from-a-child") ? 0 : 1);
    int inner = 0;
    waitpid(grandchild, &inner, 0);
    if (!WIFEXITED(inner) || WEXITSTATUS(inner) != 0)
        return 66;

    // Asking again narrows: a folder within stays, the rest of what was
    // kept goes.
    if (mkdir((inside + "/narrow").c_str(), 0700) != 0)
        return 70;
    if (!platform::keep_writes_to({ inside + "/narrow" }))
        return 71;
    if (!can_make(inside + "/narrow/new") || !refused_to_make(inside + "/after-narrowing"))
        return 72;
    // And asking for more than is held gives nothing back.
    if (!platform::keep_writes_to({ inside, outside }))
        return 73;
    if (!refused_to_make(outside + "/after-asking-for-more") || !refused_to_make(inside + "/after-asking-for-more"))
        return 74;
    return 0;
}

int exit_code_of(pid_t child)
{
    int status = 0;
    waitpid(child, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// The folders the write tests use, under the folder the test runs in and
// emptied first: `inside` and `outside`, each with a file `old`, and
// `outside` with an empty folder.
void write_tests(std::string& why)
{
    namespace fs = std::filesystem;
    std::error_code error;
    fs::path const root = fs::absolute("confine-scratch", error);
    fs::remove_all(root, error);
    std::string const inside = (root / "inside").string();
    std::string const outside = (root / "outside").string();
    fs::create_directories(root / "inside", error);
    fs::create_directories(root / "outside" / "empty", error);
    CHECK(can_make(inside + "/old"));
    CHECK(can_make(outside + "/old"));

    // Whether this kernel has the rule at all.
    {
        pid_t const probe = fork();
        if (probe == 0)
            _exit(platform::keep_writes_to({ inside }) ? 0 : 7);
        if (exit_code_of(probe) == 7) {
            CHECK(!platform::keep_writes_to({ inside }, &why));
            CHECK(!why.empty());
            std::printf("test_confine: writes are not kept here (%s); that half is not tested\n", why.c_str());
            fs::remove_all(root, error);
            return;
        }
    }
    {
        fs::path const home = fs::path(outside) / "home";
        for (char const* const file : { "keys/id", "keys/deep/er/id", "settings/other/token", "settings/other/mine/file", "settings/one/file", "documents/note", "note" }) {
            fs::create_directories((home / file).parent_path(), error);
            CHECK(can_make((home / file).string()));
        }
        fs::create_symlink(home / "keys", home / "link-to-keys", error);
        fs::create_symlink(home / "keys/id", home / "link-to-a-key", error);
        pid_t const child = fork();
        if (child == 0)
            _exit(secrets_are_kept(fs::canonical(home).string()));
        CHECK_EQ(exit_code_of(child), 0);
        fs::remove_all(home, error);
    }
    // Control: with no rule a file is made outside.
    {
        pid_t const child = fork();
        if (child == 0)
            _exit(can_make(outside + "/control") ? 0 : 1);
        CHECK_EQ(exit_code_of(child), 0);
        CHECK(fs::exists(outside + "/control"));
        fs::remove(outside + "/control", error);
    }
    // A name that is not there: said, and nothing given up.
    {
        pid_t const child = fork();
        if (child == 0) {
            std::string reason;
            if (platform::keep_writes_to({ inside, outside + "/missing" }, &reason) || reason.find("missing") == std::string::npos)
                _exit(1);
            _exit(can_make(outside + "/after-a-refusal") ? 0 : 2);
        }
        CHECK_EQ(exit_code_of(child), 0);
        fs::remove(outside + "/after-a-refusal", error);
    }
    // A file named and not a folder: it is written, and nothing is made
    // beside it.
    {
        pid_t const child = fork();
        if (child == 0) {
            if (!platform::keep_writes_to({ outside + "/old" }))
                _exit(1);
            int const fd = open((outside + "/old").c_str(), O_WRONLY | O_TRUNC);
            if (fd < 0 || write(fd, "xy", 2) != 2)
                _exit(2);
            _exit(refused_to_make(outside + "/beside") && refused_to_make(inside + "/elsewhere") ? 0 : 3);
        }
        CHECK_EQ(exit_code_of(child), 0);
    }
    // A security key's node, as the window keeps one (main.cpp's
    // keep_writes with security_key_nodes()): a stand-in file here, never a
    // real device. Kept, it opens for reading and writing as the hidraw
    // transport opens a key (platform/linux/FidoHidLinux.cpp) and takes a
    // report; a node beside it that was not kept opens for reading only, as
    // a key plugged in later is opened, and nothing is made beside them.
    {
        std::string const kept_node = outside + "/hidraw-stand-in";
        std::string const later_node = outside + "/hidraw-later";
        CHECK(can_make(kept_node));
        CHECK(can_make(later_node));
        pid_t const child = fork();
        if (child == 0) {
            if (!platform::keep_writes_to({ inside }, { kept_node }))
                _exit(1);
            int const key = open(kept_node.c_str(), O_RDWR | O_CLOEXEC);
            if (key < 0)
                _exit(2);
            unsigned char report[65] = { 0 };
            report[1] = 0xff;
            bool const sent = write(key, report, sizeof report) == static_cast<ssize_t>(sizeof report);
            close(key);
            if (!sent)
                _exit(3);
            errno = 0;
            if (!refused(open(later_node.c_str(), O_RDWR | O_CLOEXEC) < 0))
                _exit(4);
            int const reading = open(later_node.c_str(), O_RDONLY | O_CLOEXEC);
            if (reading < 0)
                _exit(5);
            close(reading);
            _exit(refused_to_make(outside + "/beside-the-node") && can_make(inside + "/after-the-node") ? 0 : 6);
        }
        CHECK_EQ(exit_code_of(child), 0);
        CHECK_EQ(fs::file_size(kept_node, error), std::uintmax_t { 65 });
        CHECK(!fs::exists(outside + "/beside-the-node"));
        fs::remove(kept_node, error);
        fs::remove(later_node, error);
    }
    {
        pid_t const child = fork();
        if (child == 0)
            _exit(writes_are_kept(inside, outside, false));
        CHECK_EQ(exit_code_of(child), 0);
        // Seen from outside the child: what it was refused is not there,
        // what it was allowed is.
        CHECK(!fs::exists(outside + "/new"));
        CHECK(!fs::exists(outside + "/from-a-child"));
        CHECK(fs::exists(outside + "/old"));
        CHECK(fs::exists(outside + "/empty"));
        CHECK(fs::exists(inside + "/from-a-child"));
        CHECK(fs::exists(inside + "/narrow/new"));
    }
    fs::remove_all(root / "inside", error);
    fs::create_directories(root / "inside", error);
    {
        pid_t const child = fork();
        if (child == 0)
            _exit(writes_are_kept(inside, outside, true));
        CHECK_EQ(exit_code_of(child), 0);
        CHECK(!fs::exists(outside + "/from-the-earlier-thread"));
    }
    fs::remove_all(root, error);
}

}
#endif

int main()
{
#if defined(__linux__)
    std::string why;
    write_tests(why);
    // A sanitizer build keeps its calls, and says so; nothing to test there.
    {
        pid_t const probe = fork();
        if (probe == 0)
            _exit(platform::forbid_new_programs() ? 0 : 7);
        int status = 0;
        waitpid(probe, &status, 0);
        if (WIFEXITED(status) && WEXITSTATUS(status) == 7) {
            CHECK(!platform::forbid_new_programs(&why));
            CHECK(!why.empty());
            std::printf("test_confine: no filter here (%s); the rest is not tested\n", why.c_str());
            return sashfold::test::report("confine");
        }
    }

    // In a child, so that the test's own process keeps its rights. The
    // child's exit code says which expectation failed: 0 is none.
    // Control first: without the filter a program starts.
    {
        pid_t const child = fork();
        if (child == 0) {
            char* const arguments[] = { const_cast<char*>("/bin/sh"), const_cast<char*>("-c"), const_cast<char*>("exit 42"), nullptr };
            execv("/bin/sh", arguments);
            _exit(1);
        }
        int status = 0;
        waitpid(child, &status, 0);
        CHECK(WIFEXITED(status));
        CHECK_EQ(WEXITSTATUS(status), 42);
    }
    {
        pid_t const child = fork();
        if (child == 0) {
            // A second thread is running before the filter goes on: it must
            // be covered as this one is.
            int started[2];
            int verdict[2];
            if (pipe(started) != 0 || pipe(verdict) != 0)
                _exit(2);
            std::thread earlier([&] {
                char go = 0;
                if (read(started[0], &go, 1) != 1)
                    _exit(3);
                char* const arguments[] = { const_cast<char*>("/bin/sh"), const_cast<char*>("-c"), const_cast<char*>("exit 42"), nullptr };
                execv("/bin/sh", arguments);
                char const refused = errno == EPERM ? 'y' : 'n';
                if (write(verdict[1], &refused, 1) != 1)
                    _exit(4);
            });
            if (!platform::forbid_new_programs())
                _exit(10);
            // Starting a program is refused, as a right the user lacks.
            char* const arguments[] = { const_cast<char*>("/bin/sh"), const_cast<char*>("-c"), const_cast<char*>("exit 42"), nullptr };
            execv("/bin/sh", arguments);
            if (errno != EPERM)
                _exit(11);
            // So is tracing.
            errno = 0;
            if (ptrace(PTRACE_TRACEME, 0, nullptr, nullptr) != -1 || errno != EPERM)
                _exit(12);
            // So is a namespace of its own, by each of the calls that make
            // one; a ring, whose requests pass no filter; another process's
            // open files; and a part of the file tree picked up to be
            // mounted elsewhere.
            errno = 0;
            if (long const made = syscall(SYS_clone, static_cast<long>(CLONE_NEWUSER | SIGCHLD), 0L, 0L, 0L, 0L); made != -1 || errno != EPERM) {
                if (made == 0)
                    _exit(0);
                _exit(20);
            }
            {
                // (Answered as by a kernel without it: the C library then
                // makes its threads by clone, whose flags can be read.)
                std::uint64_t arguments_of_clone3[8] = { CLONE_NEWUSER, 0, 0, 0, SIGCHLD, 0, 0, 0 };
                errno = 0;
                if (long const made = syscall(435, arguments_of_clone3, sizeof arguments_of_clone3); made != -1 || errno != ENOSYS) {
                    if (made == 0)
                        _exit(0);
                    _exit(21);
                }
            }
            {
                alignas(8) unsigned char ring[256] = {};
                errno = 0;
                if (syscall(425, 4, ring) != -1 || errno != EPERM)
                    _exit(22);
            }
            errno = 0;
            if (syscall(438, -1, 0, 0) != -1 || errno != EPERM)
                _exit(23);
            errno = 0;
            if (syscall(428, AT_FDCWD, "/", 0) != -1 || errno != EPERM)
                _exit(24);
            // The thread that was already running is refused too.
            if (write(started[1], "g", 1) != 1)
                _exit(13);
            char refused = 0;
            if (read(verdict[0], &refused, 1) != 1 || refused != 'y')
                _exit(14);
            earlier.join();
            // What the browser does goes on: a thread made now, a file
            // opened, memory made executable (the script engine's machine
            // code), a pipe.
            bool ran = false;
            std::thread later([&ran] { ran = true; });
            later.join();
            if (!ran)
                _exit(15);
            int const file = open("/dev/null", O_WRONLY);
            if (file < 0 || write(file, "x", 1) != 1)
                _exit(16);
            close(file);
            void* const code = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (code == MAP_FAILED || mprotect(code, 4096, PROT_READ | PROT_EXEC) != 0)
                _exit(17);
            // Asking twice is harmless.
            if (!platform::forbid_new_programs())
                _exit(18);
            // A child made now inherits the filter: it cannot start a
            // program either.
            pid_t const grandchild = fork();
            if (grandchild == 0) {
                execv("/bin/sh", arguments);
                _exit(errno == EPERM ? 0 : 1);
            }
            int inner = 0;
            waitpid(grandchild, &inner, 0);
            if (!WIFEXITED(inner) || WEXITSTATUS(inner) != 0)
                _exit(19);
            _exit(0);
        }
        int status = 0;
        waitpid(child, &status, 0);
        CHECK(WIFEXITED(status));
        CHECK_EQ(WIFEXITED(status) ? WEXITSTATUS(status) : -1, 0);
    }
#elif defined(_WIN32)
    // Control first: before the right is given up a program starts.
    CHECK_EQ(run_cmd_exit_42(), 42);
    // A thread that is running before the job goes on is covered as the
    // rest of the process is.
    HANDLE const go = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    int from_earlier_thread = 0;
    std::thread earlier([&] {
        WaitForSingleObject(go, INFINITE);
        from_earlier_thread = run_cmd_exit_42();
    });
    std::string why;
    bool const given_up = platform::forbid_new_programs(&why);
    // Wine keeps a job's limit without enforcing it: the call must say so
    // there, and the rest cannot be tested. On Windows it must hold.
    HMODULE const ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!given_up && ntdll != nullptr && GetProcAddress(ntdll, "wine_get_version") != nullptr) {
        CHECK(!why.empty());
        CHECK_EQ(run_cmd_exit_42(), 42);
        SetEvent(go);
        earlier.join();
        CloseHandle(go);
        std::printf("test_confine: no limit held here (%s); the rest is not tested\n", why.c_str());
        return sashfold::test::report("confine");
    }
    CHECK(given_up);
    CHECK(why.empty());
    // Starting a program is refused, here and on the earlier thread, and
    // asking twice changes nothing.
    CHECK_EQ(run_cmd_exit_42(), -1);
    SetEvent(go);
    earlier.join();
    CloseHandle(go);
    CHECK_EQ(from_earlier_thread, -1);
    CHECK(platform::forbid_new_programs(&why));
    CHECK_EQ(run_cmd_exit_42(), -1);
    // Leaving the job is refused too.
    CHECK_EQ(run_cmd_exit_42(CREATE_BREAKAWAY_FROM_JOB), -1);
    // The writes are not kept anywhere yet, and the call says so.
    why.clear();
    CHECK(!platform::keep_writes_to({}, &why));
    CHECK(!why.empty());
#else
    std::string why;
    CHECK(!platform::forbid_new_programs(&why));
    CHECK(!why.empty());
    why.clear();
    CHECK(!platform::keep_writes_to({}, &why));
    CHECK(!why.empty());
#endif
    return sashfold::test::report("confine");
}
