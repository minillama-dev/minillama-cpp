#pragma once

#include <functional>
#include <string>

namespace minillama::tray {

bool set_autostart(bool enable);
bool is_autostart_enabled();
void open_dashboard_in_browser(int port = 11434);

// Blocking Win32 system tray event loop (icon + Open Dashboard / Quit menu)
int run_tray_loop(int http_port, std::function<void()> on_quit);

} // namespace minillama::tray
