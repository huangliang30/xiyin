#pragma once

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace music {
struct SystemFontFamily {
    std::string id;       // Persist this, not the index in the sorted list.
    std::string name;     // Chinese label when available, English/native otherwise.
    std::string english;  // Empty if the font declares no English name.
    std::vector<std::string> aliases; // Localized family names, for search/migration.
};
struct SystemFontData {
    std::vector<unsigned char> bytes;
    int faceIndex=0;      // ImFontConfig::FontNo; not always zero in .ttc files.
};

// Lazy process-wide snapshot of DirectWrite's local, installed collections.
// No registry/file paths from application preferences are accepted.
std::vector<SystemFontFamily> enumerateSystemFonts() noexcept;
// Only an installed family ID or family alias. A missing or unsupported face
// returns nullptr. Use FontDataOwnedByAtlas=false and retain the result until
// the consuming atlas is done with it; treat the byte buffer as immutable.
std::shared_ptr<SystemFontData> loadSystemFont(std::string_view id,bool bold=false) noexcept;
}
