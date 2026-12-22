#include "platform/FileChooser.h"

#include "platform/macos/Objc.h"

// The system's own chooser: an NSOpenPanel, run until the reader answers.
// The window's loop waits for it, as it does for any panel of the system's.

#include <utility>

namespace sashfold::platform {

namespace {

using namespace objc;

class PanelChooser final : public FileChooser {
public:
    explicit PanelChooser(std::optional<std::vector<std::string>> result)
        : m_result(std::move(result))
    {
    }
    std::optional<std::vector<std::string>> take_result() override { return std::exchange(m_result, std::nullopt); }
    bool unavailable() const override { return false; }

private:
    std::optional<std::vector<std::string>> m_result;
};

}

std::unique_ptr<FileChooser> open_file_chooser(FileChoice choice, std::function<void()> wake)
{
    Pool const pool;
    std::vector<std::string> chosen;
    id const panel = Msg<id()>::call(cls("NSOpenPanel"), "openPanel");
    if (panel) {
        Msg<void(BOOL)>::call(panel, "setCanChooseFiles:", choice.directory ? NO : YES);
        Msg<void(BOOL)>::call(panel, "setCanChooseDirectories:", choice.directory ? YES : NO);
        Msg<void(BOOL)>::call(panel, "setAllowsMultipleSelection:", choice.multiple ? YES : NO);
        if (!choice.title.empty())
            Msg<void(id)>::call(panel, "setMessage:", string(choice.title));
        // The kinds asked for, as the extensions their patterns name
        // ("*.png"); a pattern that names none allows everything.
        id const extensions = Msg<id()>::call(cls("NSMutableArray"), "array");
        bool everything = choice.filters.empty();
        for (FileFilter const& filter : choice.filters) {
            for (std::string const& pattern : filter.patterns) {
                std::size_t const dot = pattern.rfind('.');
                std::string const extension = dot == std::string::npos ? std::string() : pattern.substr(dot + 1);
                if (extension.empty() || extension.find_first_of("*?[") != std::string::npos)
                    everything = true;
                else
                    Msg<void(id)>::call(extensions, "addObject:", string(extension));
            }
        }
        if (!everything && !choice.directory && Msg<unsigned long()>::call(extensions, "count") > 0) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            Msg<void(id)>::call(panel, "setAllowedFileTypes:", extensions);
#pragma clang diagnostic pop
        }
        if (Msg<long()>::call(panel, "runModal") == 1) {
            id const urls = Msg<id()>::call(panel, "URLs");
            unsigned long const count = urls ? Msg<unsigned long()>::call(urls, "count") : 0;
            for (unsigned long i = 0; i < count; ++i) {
                std::string const path = utf8(Msg<id()>::call(Msg<id(unsigned long)>::call(urls, "objectAtIndex:", i), "path"));
                if (!path.empty())
                    chosen.push_back(path);
            }
        }
    }
    if (wake)
        wake();
    // No panel at all is no chooser, and the window shows its own; a panel
    // dismissed is an answer of nothing chosen.
    if (!panel)
        return std::make_unique<PanelChooser>(std::nullopt);
    return std::make_unique<PanelChooser>(std::move(chosen));
}

}
