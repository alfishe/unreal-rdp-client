// SPDX-License-Identifier: GPL-3.0-or-later
// Platforms without a web view host yet.
#include "app/web_dialog.h"

namespace urdpc {

std::optional<std::string> run_web_dialog(const WebDialog&) { return std::nullopt; }
bool web_dialogs_available() { return false; }
bool run_web_window(const WebDialog&, WebApp&, int, int) { return false; }
bool activate_process(int64_t) { return false; }

}  // namespace urdpc
