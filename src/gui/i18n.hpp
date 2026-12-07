// User-visible strings (Section 15.1). Interface text is written in English
// and passed through T(); a catalog file "<config>/language.json" mapping
// English text to translations replaces it at run time. Untranslated strings
// fall back to English. All text is UTF-8.
#pragma once

#include <filesystem>
#include <string>

namespace packer::gui {

// Loads a translation catalog; returns false (keeping English) when the file
// is missing or invalid. Entries whose printf conversion specifiers disagree
// with their English key are rejected so translated text can never cause
// format-string mismatches.
bool load_catalog(const std::filesystem::path& file);
// Clears any loaded translation catalog (restores built-in English strings).
void clear_catalog();
const char* T(const char* english);

} // namespace packer::gui
