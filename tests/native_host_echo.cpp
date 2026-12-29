// A native messaging host for the tests: it answers each message it is sent
// with the message and the arguments it was started with, and ends when it
// is told to or when its input does. A message is its length as four bytes
// in the machine's order, then that many bytes of JSON.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#endif

namespace {

bool read_all(char* into, std::size_t count)
{
    return std::fread(into, 1, count, stdin) == count;
}

void send(std::string const& json)
{
    std::uint32_t const length = static_cast<std::uint32_t>(json.size());
    std::fwrite(&length, sizeof length, 1, stdout);
    std::fwrite(json.data(), 1, json.size(), stdout);
    std::fflush(stdout);
}

std::string quoted(std::string const& text)
{
    std::string out = "\"";
    for (char const c : text) {
        if (c == '"' || c == '\\')
            out += '\\';
        out += c;
    }
    return out + "\"";
}

}

int main(int argc, char** argv)
{
#if defined(_WIN32)
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    std::string arguments = "[";
    for (int i = 1; i < argc; ++i)
        arguments += (i > 1 ? "," : "") + quoted(argv[i]);
    arguments += "]";
    for (;;) {
        std::uint32_t length = 0;
        if (!read_all(reinterpret_cast<char*>(&length), sizeof length) || length > (1u << 20))
            return 0;
        std::string message(length, '\0');
        if (length > 0 && !read_all(message.data(), length))
            return 0;
        if (message.find("\"quit\"") != std::string::npos)
            return 0;
        // What is no JSON, and what is more than a host may send: for the
        // browser's refusals of them.
        if (message.find("\"garbage\"") != std::string::npos) {
            send("this is not JSON");
            continue;
        }
        send("{\"echo\":" + message + ",\"arguments\":" + arguments + "}");
    }
}
