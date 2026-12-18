#pragma once
#include <string>

// ---------------------------------------------------------------------------
// Persistent settings for the built-in game selector frontend.
//
// Modelled after krkrsdl3's Switch launcher (switch_config.h):
//   Switch  : sdmc:/advhd-emu.ini
//   Desktop : $XDG_CONFIG_HOME/advhd-emu/launcher.ini
//             (or ~/.config/advhd-emu/launcher.ini)
// ---------------------------------------------------------------------------
namespace advhd {

struct LauncherConfig {
    // "" / "auto" means follow the default renderer priority.
    // Otherwise one of the names accepted by --renderer.
    std::string renderer;
    // Last launched game directory; used to pre-select it in the browser.
    std::string last_target;
};

std::string LauncherConfigPath();
LauncherConfig LoadLauncherConfig();
void SaveLauncherConfig(const LauncherConfig &cfg);

// Startup diagnostics: prints to stderr (on Switch stderr is redirected to
// sdmc:/advhd-emu-run.log by main).
void BootLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

} // namespace advhd
