#include "platform/linux/SecretPlaces.h"

#include <algorithm>
#include <cstdlib>
#include <string_view>

#include <pwd.h>
#include <unistd.h>

namespace sashfold::platform {

namespace {

// Under the home folder.
constexpr std::string_view at_home[] = {
    // Keys, and what signs in to other machines.
    ".ssh", ".gnupg", ".pki", ".password-store", ".netrc", ".git-credentials", ".aws", ".azure", ".kube", ".docker/config.json",
    ".vault-token", ".terraform.d/credentials.tfrc.json", ".npmrc", ".pypirc", ".cargo/credentials", ".cargo/credentials.toml",
    // What was typed in a shell, passwords among it.
    ".bash_history", ".zsh_history", ".python_history",
    // Other browsers and mail programs.
    ".mozilla", ".librewolf", ".waterfox", ".thunderbird", ".tor-browser",
    "snap/firefox", "snap/chromium", "snap/brave", "snap/thunderbird",
    ".var/app/org.mozilla.firefox", ".var/app/org.mozilla.Thunderbird", ".var/app/io.gitlab.librewolf-community",
    ".var/app/com.google.Chrome", ".var/app/org.chromium.Chromium", ".var/app/com.brave.Browser", ".var/app/com.microsoft.Edge",
    ".var/app/com.vivaldi.Vivaldi", ".var/app/com.opera.Opera",
    // Password managers and wallets.
    ".var/app/com.onepassword.OnePassword", ".var/app/com.bitwarden.desktop", ".var/app/org.keepassxc.KeePassXC",
    ".bitcoin", ".electrum", ".ethereum",
};
// Under the folder for settings (~/.config).
constexpr std::string_view in_settings[] = {
    "mozilla", "google-chrome", "google-chrome-beta", "google-chrome-unstable", "chromium", "BraveSoftware", "microsoft-edge", "vivaldi",
    "opera", "1Password", "op", "Bitwarden", "Bitwarden CLI", "keepassxc", "KeePass", "gcloud", "gh", "hub", "git/credentials",
    "rclone", "sops", "Signal",
};
// Under the folder for data (~/.local/share).
constexpr std::string_view in_data[] = { "keyrings", "kwalletd", "password-store", "gnupg", "TelegramDesktop" };

// Under the folder of a browser that keeps its bookmarks in a file of their own.
constexpr std::string_view chromium_family[] = { "google-chrome", "chromium", "Brave-Browser", "microsoft-edge", "vivaldi", "opera" };

}

std::vector<std::string> secret_places()
{
    std::vector<std::string> out;
    auto const add = [&out](std::filesystem::path const& base, auto const& names) {
        for (std::string_view const name : names) {
            std::error_code error;
            std::filesystem::path const place = std::filesystem::weakly_canonical(base / name, error);
            if (!error && place.has_relative_path() && std::find(out.begin(), out.end(), place.string()) == out.end())
                out.push_back(place.string());
        }
    };
    std::vector<std::filesystem::path> homes;
    if (char const* const home = std::getenv("HOME"); home != nullptr && *home == '/')
        homes.emplace_back(home);
    // (Asked once: the answer is in memory that every asker shares.)
    static std::string const of_the_account = [] {
        passwd const* const account = ::getpwuid(::getuid());
        return std::string(account != nullptr && account->pw_dir != nullptr ? account->pw_dir : "");
    }();
    if (of_the_account.starts_with('/'))
        homes.emplace_back(of_the_account);
    for (std::filesystem::path const& home : homes) {
        add(home, at_home);
        add(home / ".config", in_settings);
        add(home / ".local/share", in_data);
    }
    if (char const* const settings = std::getenv("XDG_CONFIG_HOME"); settings != nullptr && *settings == '/')
        add(settings, in_settings);
    if (char const* const data = std::getenv("XDG_DATA_HOME"); data != nullptr && *data == '/')
        add(data, in_data);
    return out;
}

bool is_under(std::string const& path, std::string const& place)
{
    return path.starts_with(place) && (path.size() == place.size() || path[place.size()] == '/');
}

bool is_bookmarks_of_a_browser(std::filesystem::path const& path)
{
    // <profiles>/<profile>/bookmarkbackups/<a dated copy>
    std::string const extension = path.extension().string();
    std::filesystem::path const folder = path.parent_path();
    if (folder.filename() == "bookmarkbackups" && (extension == ".jsonlz4" || extension == ".json")) {
        std::filesystem::path const profiles = folder.parent_path().parent_path();
        return profiles.filename() == "firefox" || profiles.filename() == ".librewolf";
    }
    // <browser>/<profile>/Bookmarks
    std::string const browser = folder.parent_path().filename().string();
    return path.filename() == "Bookmarks"
        && std::find(std::begin(chromium_family), std::end(chromium_family), browser) != std::end(chromium_family);
}

}
