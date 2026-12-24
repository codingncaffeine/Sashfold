#pragma once
// The folders a system keeps for its user. Of those, the browser needs one:
// where downloads go.
#include <string>
#include <string_view>

namespace sashfold::platform {

// The folder the system names for downloads, whether or not it has been
// made yet. On Linux it is the XDG_DOWNLOAD_DIR of the desktop's
// user-dirs.dirs file, which is how a desktop in another language says
// where its Téléchargements or Descargas folder is; on Windows it is the
// Downloads known folder, which the user may have moved. Where the system
// names none, it is Downloads in the home folder. Empty only when there is
// no home folder either.
std::string downloads_folder();

// One folder out of the text of a user-dirs.dirs file: the value of the
// line `<key>="$HOME/<path>"` or `<key>="/<path>"`, the last such line when
// there are several, with the home folder put in. Empty when the file has
// no such line, or names the home folder itself, which is how the file
// says that the user has no folder of that kind.
std::string xdg_user_folder(std::string_view user_dirs, std::string_view key, std::string_view home);

}
