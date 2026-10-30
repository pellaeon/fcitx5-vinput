#pragma once

#include <string>

namespace vinput::clipboard {

// Copies UTF-8 text through the desktop's clipboard helper. This may block for
// up to three seconds and should run outside the input method's event loop.
// Diagnostics never contain the supplied text. Empty input leaves the clipboard unchanged.
bool CopyToClipboard(const std::string& text, std::string* error = nullptr);

} // namespace vinput::clipboard
