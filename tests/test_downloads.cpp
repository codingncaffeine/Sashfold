#include "Test.h"

#include "net/Url.h"
#include "platform/UserFolders.h"
#include "ui/Downloads.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

// Downloads as fetch: file names from Content-Disposition and URLs, always a
// single safe component; bytes land under a fresh name; the mark of the web
// is written where the OS has one.

using namespace sashfold;
using namespace sashfold::ui;

namespace {

net::Url url_of(std::string const& text)
{
    auto const url = net::parse_url(text);
    CHECK(url.has_value());
    return url ? *url : net::Url {};
}

std::string name_for(char const* disposition, std::string const& url)
{
    std::string const header = disposition ? disposition : "";
    return download_file_name(disposition ? &header : nullptr, url_of(url));
}

std::string read_all(std::filesystem::path const& path)
{
    std::ifstream file(path, std::ios::binary);
    std::ostringstream stream;
    stream << file.rdbuf();
    return std::move(stream).str();
}

} // namespace

int main()
{
    // --- Renderable or not --------------------------------------------------------
    CHECK(is_renderable_content_type("text/html; charset=utf-8"));
    CHECK(is_renderable_content_type("TEXT/PLAIN"));
    CHECK(is_renderable_content_type("application/json"));
    CHECK(is_renderable_content_type(""));
    CHECK(!is_renderable_content_type("application/octet-stream"));
    CHECK(!is_renderable_content_type("application/pdf"));
    CHECK(is_renderable_content_type("image/png"));
    CHECK(!is_renderable_content_type("application/zip"));
    // How each is shown (HTML §7.4): a page, text, an image or media
    // document, or a download.
    CHECK(document_kind("text/html; charset=utf-8") == DocumentKind::Page);
    CHECK(document_kind("application/xhtml+xml") == DocumentKind::Page);
    CHECK(document_kind("") == DocumentKind::Page);
    CHECK(document_kind("Application/JSON; charset=utf-8") == DocumentKind::Text);
    CHECK(document_kind("application/ld+json") == DocumentKind::Text);
    CHECK(document_kind("application/rss+xml") == DocumentKind::Text);
    CHECK(document_kind("text/xml") == DocumentKind::Text);
    CHECK(document_kind("application/javascript") == DocumentKind::Text);
    CHECK(document_kind("text/css") == DocumentKind::Text);
    // An SVG file opened on its own is a document with scripts and styles.
    CHECK(document_kind("image/svg+xml") == DocumentKind::Page);
    CHECK(document_kind("Image/SVG+XML; charset=utf-8") == DocumentKind::Page);
    // Other XML is a page only when it holds something to draw.
    CHECK(document_kind("text/xml", "<?xml version=\"1.0\"?><feed><entry/></feed>") == DocumentKind::Text);
    CHECK(document_kind("text/xml", "<html xmlns=\"http://www.w3.org/1999/xhtml\"/>") == DocumentKind::Page);
    CHECK(document_kind("application/xml", "<svg xmlns=\"http://www.w3.org/2000/svg\"/>") == DocumentKind::Page);
    CHECK(document_kind("application/rss+xml", "<?xml-stylesheet href=\"a.css\"?><rss/>") == DocumentKind::Page);
    CHECK(document_kind("IMAGE/JPEG") == DocumentKind::Image);
    CHECK(document_kind("image/webp") == DocumentKind::Image);
    CHECK(document_kind("image/x-photoshop") == DocumentKind::Download);
    CHECK(document_kind("video/mp4") == DocumentKind::Media);
    CHECK(document_kind("audio/mpeg") == DocumentKind::Media);
    CHECK(document_kind("video/x-msvideo") == DocumentKind::Download);
    CHECK(document_kind("application/octet-stream") == DocumentKind::Download);
    CHECK(document_kind("application/jsonx") == DocumentKind::Download);

    // --- File names ------------------------------------------------------------------
    CHECK_EQ(name_for("attachment; filename=\"report.pdf\"", "https://x.test/dl?id=9"), "report.pdf");
    CHECK_EQ(name_for("attachment; filename=plain.bin", "https://x.test/dl"), "plain.bin");
    CHECK_EQ(name_for("attachment; filename=\"a.txt\"; filename*=UTF-8''caf%C3%A9%20menu.txt",
                 "https://x.test/dl"),
        "caf\xC3\xA9 menu.txt"); // the extended form wins
    // Inside a quoted string a backslash is a quoted-pair escape (RFC 7230), so
    // an unescaped one vanishes and an escaped one becomes a separator to
    // neutralize.
    CHECK_EQ(name_for("inline; filename=\"..\\..\\evil.exe\"", "https://x.test/dl"), "....evil.exe");
    CHECK_EQ(name_for("inline; filename=\"..\\\\..\\\\evil.exe\"", "https://x.test/dl"), ".._.._evil.exe");
    CHECK_EQ(name_for("attachment; filename=\"/etc/passwd\"", "https://x.test/dl"), "_etc_passwd");
    CHECK_EQ(name_for("attachment; filename=\"con\"", "https://x.test/dl"), "con_");
    CHECK_EQ(name_for("attachment; filename=\"  \"", "https://x.test/dl"), "download");
    CHECK_EQ(name_for("attachment", "https://x.test/files/archive%20one.zip"), "archive one.zip");
    CHECK_EQ(name_for(nullptr, "https://x.test/files/photo.jpg?x=1"), "photo.jpg");
    CHECK_EQ(name_for(nullptr, "https://x.test/files/"), "download");
    CHECK_EQ(name_for(nullptr, "https://x.test/"), "download");
    CHECK_EQ(name_for(nullptr, "data:application/octet-stream;base64,AAAA"), "download");

    // --- Saving ----------------------------------------------------------------------
    std::error_code error;
    std::filesystem::path const folder = std::filesystem::temp_directory_path(error)
        / "sashfold-test-downloads";
    std::filesystem::remove_all(folder, error);
    std::vector<std::uint8_t> const bytes = { 'h', 'e', 'l', 'l', 'o' };
    net::Url const source = url_of("https://x.test/files/note.txt");

    DownloadResult const first = save_download(folder.string(), "note.txt", bytes, source,
        "https://x.test/");
    CHECK(first.error.empty());
    CHECK_EQ(first.file_name, "note.txt");
    CHECK_EQ(read_all(first.path), "hello");
#ifdef _WIN32
    CHECK(first.marked);
    std::string const zone = read_all(std::filesystem::path(first.path + ":Zone.Identifier"));
    CHECK(zone.find("ZoneId=3") != std::string::npos);
    CHECK(zone.find("HostUrl=https://x.test/files/note.txt") != std::string::npos);
    CHECK(zone.find("ReferrerUrl=https://x.test/") != std::string::npos);
#endif

    // A second download with the same name never overwrites the first.
    std::vector<std::uint8_t> const other = { 'b', 'y', 'e' };
    DownloadResult const second = save_download(folder.string(), "note.txt", other, source, "");
    CHECK(second.error.empty());
    CHECK_EQ(second.file_name, "note (1).txt");
    CHECK_EQ(read_all(second.path), "bye");
    CHECK_EQ(read_all(first.path), "hello");
    DownloadResult const third = save_download(folder.string(), "note.txt", other, source, "");
    CHECK_EQ(third.file_name, "note (2).txt");

    // An unwritable folder is an error, not a crash.
    DownloadResult const nowhere = save_download((folder / "note.txt").string(), "x.bin", bytes,
        source, "");
    CHECK(!nowhere.error.empty());
    CHECK(nowhere.path.empty());

    // --- Where downloads go ---------------------------------------------------------
    // The desktop's user-dirs.dirs file names the folder: under the home
    // folder or by a whole path, whatever the folder is called in the
    // user's language.
    using platform::xdg_user_folder;
    std::string const dirs = "# This file is written by xdg-user-dirs-update\n"
                             "XDG_DESKTOP_DIR=\"$HOME/Bureau\"\n"
                             "XDG_DOWNLOAD_DIR=\"$HOME/T\xC3\xA9l\xC3\xA9" "chargements\"\n"
                             "XDG_MUSIC_DIR=\"/srv/music/\"\n";
    CHECK_EQ(xdg_user_folder(dirs, "XDG_DOWNLOAD_DIR", "/home/reader"), "/home/reader/T\xC3\xA9l\xC3\xA9" "chargements");
    CHECK_EQ(xdg_user_folder(dirs, "XDG_DESKTOP_DIR", "/home/reader/"), "/home/reader/Bureau");
    CHECK_EQ(xdg_user_folder(dirs, "XDG_MUSIC_DIR", "/home/reader"), "/srv/music");
    CHECK_EQ(xdg_user_folder(dirs, "XDG_VIDEOS_DIR", "/home/reader"), "");
    // Spaces around the name and the sign, a backslash before a character
    // that would mean something to a shell, and the last line wins.
    CHECK_EQ(xdg_user_folder("  XDG_DOWNLOAD_DIR = \"$HOME/My \\\"own\\\" files\"\n", "XDG_DOWNLOAD_DIR", "/home/reader"),
        "/home/reader/My \"own\" files");
    CHECK_EQ(xdg_user_folder("XDG_DOWNLOAD_DIR=\"$HOME/First\"\nXDG_DOWNLOAD_DIR=\"$HOME/Second\"", "XDG_DOWNLOAD_DIR", "/home/reader"),
        "/home/reader/Second");
    // The home folder itself is the file's way of saying there is none; a
    // line that is not a folder's is passed over.
    CHECK_EQ(xdg_user_folder("XDG_DOWNLOAD_DIR=\"$HOME/\"\n", "XDG_DOWNLOAD_DIR", "/home/reader"), "");
    CHECK_EQ(xdg_user_folder("XDG_DOWNLOAD_DIR=\"/home/reader\"\n", "XDG_DOWNLOAD_DIR", "/home/reader/"), "");
    CHECK_EQ(xdg_user_folder("XDG_DOWNLOAD_DIR=\"Downloads\"\n", "XDG_DOWNLOAD_DIR", "/home/reader"), "");
    CHECK_EQ(xdg_user_folder("XDG_DOWNLOAD_DIR=$HOME/Downloads\n", "XDG_DOWNLOAD_DIR", "/home/reader"), "");
    CHECK_EQ(xdg_user_folder("XDG_DOWNLOAD_DIR=\"$HOME/Unclosed\n", "XDG_DOWNLOAD_DIR", "/home/reader"), "");
    CHECK_EQ(xdg_user_folder("XDG_DOWNLOAD_DIRECTORY=\"$HOME/Other\"\n", "XDG_DOWNLOAD_DIR", "/home/reader"), "");
    CHECK_EQ(xdg_user_folder("#XDG_DOWNLOAD_DIR=\"$HOME/Commented\"\n", "XDG_DOWNLOAD_DIR", "/home/reader"), "");
    CHECK_EQ(xdg_user_folder("XDG_DOWNLOAD_DIR=\"$HOME/Files\"\n", "XDG_DOWNLOAD_DIR", ""), "");
#ifndef _WIN32
    // The system's answer, with a home folder of this test's own: the
    // folder the file names, and Downloads in the home folder when there
    // is no file, when it names none, and when it names the home folder.
    // The folder need not be there yet.
    {
        std::filesystem::path const home = folder / "home";
        std::filesystem::create_directories(home / ".config", error);
        setenv("HOME", home.string().c_str(), 1);
        unsetenv("XDG_CONFIG_HOME");
        CHECK_EQ(platform::downloads_folder(), (home / "Downloads").string());
        std::ofstream(home / ".config" / "user-dirs.dirs") << "XDG_DOWNLOAD_DIR=\"$HOME/Descargas\"\n";
        CHECK_EQ(platform::downloads_folder(), (home / "Descargas").string());
        CHECK(!std::filesystem::exists(home / "Descargas"));
        std::ofstream(home / ".config" / "user-dirs.dirs") << "XDG_DOWNLOAD_DIR=\"$HOME/\"\n";
        CHECK_EQ(platform::downloads_folder(), (home / "Downloads").string());
        std::ofstream(home / ".config" / "user-dirs.dirs") << "XDG_DESKTOP_DIR=\"$HOME/Desktop\"\n";
        CHECK_EQ(platform::downloads_folder(), (home / "Downloads").string());
        // The configuration folder is where the system says it is.
        std::filesystem::create_directories(home / "elsewhere", error);
        std::ofstream(home / "elsewhere" / "user-dirs.dirs") << "XDG_DOWNLOAD_DIR=\"/mnt/files\"\n";
        setenv("XDG_CONFIG_HOME", (home / "elsewhere").string().c_str(), 1);
        CHECK_EQ(platform::downloads_folder(), "/mnt/files");
        unsetenv("HOME");
        CHECK_EQ(platform::downloads_folder(), "");
    }
#else
    // The Downloads known folder is there for every user.
    CHECK(!platform::downloads_folder().empty());
#endif

    std::filesystem::remove_all(folder, error); // only this test's own folder
    return sashfold::test::report("downloads");
}
