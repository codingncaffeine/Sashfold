#include "ui/PageAsks.h"

namespace sashfold::ui::asks {

bool is_for_own_pages(PageAsk const& ask)
{
    if (auto const* const plain = std::get_if<Plain>(&ask)) {
        switch (plain->what) {
        case Plain::What::ClearSessionStorage:
        case Plain::What::TakeSettings:
        case Plain::What::DownloadsSeen:
        case Plain::What::SecurityKeySettings:
        case Plain::What::OpenPagesAsHomes: return true;
        case Plain::What::CloseTab:
        case Plain::What::SelectTab:
        case Plain::What::PasteIntoPage:
        case Plain::What::NewPrivateTab:
        case Plain::What::CaptureRulesChanged:
        case Plain::What::Wake: return false;
        }
        return true;
    }
    if (auto const* const files = std::get_if<ChooseFiles>(&ask))
        return files->what != ChooseFiles::For::Input;
    return std::holds_alternative<PutOnTheme>(ask) || std::holds_alternative<SetThemePresets>(ask) || std::holds_alternative<SetContainers>(ask)
        || std::holds_alternative<SetNotificationSite>(ask) || std::holds_alternative<ForgetZoom>(ask) || std::holds_alternative<MayAskAgain>(ask)
        || std::holds_alternative<PreviewDownloadBar>(ask) || std::holds_alternative<Search>(ask) || std::holds_alternative<DockExtension>(ask);
}

std::vector<std::uint8_t> encode(PageAsk const& ask) { return encode_one_of(ask); }
std::optional<PageAsk> decode(std::uint8_t const* bytes, std::size_t size) { return decode_one_of<PageAsk>(bytes, size); }

}
